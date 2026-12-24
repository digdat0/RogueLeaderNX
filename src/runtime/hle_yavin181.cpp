// RL-NX (Stage181): the three heaviest game-thread leaves of Revenge on Yavin (console profile of 4979): the ship trails
// (7FC7B278, 4.6 ms a frame), the collision tree walk (7FCA522C with its box tests, 1.6 ms) and two GX senders that fed the
// gather pipe a few bytes at a time (7FD2731C, 8003218C). The translated bodies keep every value in the guest stack and are up
// to 35 KB each; here the values stay in registers and each packet is handed over in one piece.
//
// Rules: nothing is written before every operand is known to be readable, anything unusual goes to the translated body, and
// float operations keep the original's rounding (this file is built with -ffp-contract=off).
// PC test program: R2_YAVIN_VERIFY=1 runs both ways and compares pipe bytes and memory. Names follow the guest's fields.
#include "funcs.h"
#include "runtime.h"
#include "native_span.h"
#include "hw/gx_fifo.h"
#include <cstdlib>
#include <cstring>
#include <vector>
#include <arm_neon.h>                               // RL-NX (Stage183): the PC test program has a stand-in

namespace rt {
extern u64 g_safepoints;                            // threads.cpp: guest code may have run (RL-NX, Stage184)
#if defined(RL_NX_PCTEST)
extern bool g_pcSide;                               // R2_COMPARE
extern unsigned g_pcFrame;
u32 gxPcTapPos(u32& pending);                       // gx_fifo.cpp: where the next pipe byte goes
void gxPcTapRead(u32 pos, u32 pending, std::vector<u8>& out);
#endif
namespace {
constexpr u32 kR2 = 0x8009EA20u, kR13 = 0x8009ADA0u;
constexpr u32 kGx = kR13 - 0x5240u;                 // pointer to the GX library's state

// which: 1 trails, 2 collision tree, 4 GX senders, 8 scattered objects (RL-NX, Stage183), 16 repeated models (Stage184)
bool on(u32 which) {
#if defined(RL_NX_PCTEST)
    static const u32 mask = [] { const char* e = getenv("R2_YAVIN181"); return e ? u32(atoi(e)) : 31u; }();
    if (!g_pcSide || !(mask & which)) return false;
#endif
    (void)which;
    return !g_trace && !RT_WATCHING();
}
#if defined(RL_NX_PCTEST)
bool verifying() { static const bool v = [] { const char* e = getenv("R2_YAVIN_VERIFY"); return e && *e == '1'; }(); return v; }
struct Tally {
    const char* name; u32 every; u32 runs = 0, bad = 0, given = 0;
    void add(bool ok) { ++runs; if (!ok && ++bad <= 8) logf("yavin", "%s: run %u DIFFERS", name, runs); report(); }
    void report() const { if (runs % every == 0 && runs) logf("yavin", "%s: %u runs, %u differ, %u given back", name, runs, bad, given); }
};
Tally s_vTrail{"trails", 200}, s_vTree{"tree", 100000}, s_vMtx{"matrix", 50000}, s_vVcd{"vertex descriptor", 100000};
#endif

float konst(u32 a) { return bflt(rd32(a)); }

// ---- ship trails --------------------------------------------------------------------------------------------------------
// A trail is a ring of 28-byte points, newest first (+0 position, +C direction, +18 fade), drawn as two crossed ribbons: one
// strip of ten vertices (position, u16 texture coordinate) a segment.
struct V3 { float x, y, z; };
inline V3 loadV(const u8* p) { return {bflt(ld32be(p)), bflt(ld32be(p + 4)), bflt(ld32be(p + 8))}; }
inline V3 cross(const V3& a, const V3& b) { // 7FC8FC40
    return {fmaF(a.y, b.z, -(a.z * b.y)), fmaF(a.z, b.x, -(a.x * b.z)), a.x * b.y - a.y * b.x};
}
inline V3 unit(const V3& v) { // 7FC90D24
    const double x = v.x, y = v.y, z = v.z;
    const double k = 1.0 / __builtin_sqrt(rsingle(fma_(z, z, rsingle(x * x)) + rsingle(y * y)));
    return {float(x * k), float(y * k), float(z * k)};
}
inline V3 blend(const V3& a, const V3& b, float h) { return {fmaF(a.x, h, b.x * h), fmaF(a.y, h, b.y * h), fmaF(a.z, h, b.z * h)}; }
inline float clampF(float v, float lo, float hi) { v = (v - lo) >= 0.0f ? v : lo; return (hi - v) >= 0.0f ? v : hi; }

// RL-NX (Stage183): the four corners round a point: +-w along the second and the first normal, as big-endian x, y, z. Two
// roundings each (double, then float), as the translated body. A segment's far corners are the next one's near corners.
struct Corners { uint8x16_t v[4]; };
inline Corners corners(const V3& p, const V3& n1, const V3& n2, double w) {
    const float64x2_t pxy = {p.x, p.y}, pz = {p.z, 0.0}, up = vdupq_n_f64(w), down = vdupq_n_f64(-w);
    const float64x2_t axy = {n2.x, n2.y}, az = {n2.z, 0.0}, bxy = {n1.x, n1.y}, bz = {n1.z, 0.0};
    const auto at = [&](float64x2_t nxy, float64x2_t nz, float64x2_t d) {
        return vrev32q_u8(vreinterpretq_u8_f32(vcombine_f32(vcvt_f32_f64(vfmaq_f64(pxy, nxy, d)), vcvt_f32_f64(vfmaq_f64(pz, nz, d)))));
    };
    return {{at(axy, az, up), at(bxy, bz, up), at(axy, az, down), at(bxy, bz, down)}};
}
// RL-NX (Stage183): the normals of a segment (four square roots and four divides) depend on three neighbouring points only,
// and a point never moves once it is laid down, so from frame to frame all but the newest are the same. They are kept a ring
// slot, with a copy of the slot's 24 input bytes. gen names one content of one slot and is never used twice; a kept pair is
// taken only if the bytes are equal and all three gens are the ones it was made from. The tag only finds the place.
constexpr u32 kRing = 80, kRingSets = 64, kRingWays = 4; // Yavin's rings have 75 points; 1.3 MB
struct alignas(64) RingSlot { u8 raw[24]; V3 m1, m2; u32 gen, from[3]; };
struct alignas(64) Ring { u32 self, tick; RingSlot slot[kRing]; };
Ring s_rings[kRingSets][kRingWays];
u32 s_ringGen = 0, s_ringTick = 0, s_ringHalf = 0;
#if defined(RL_NX_PCTEST)
u32 s_ringKept = 0, s_ringMade = 0, s_ringNew = 0, s_ringNone = 0, s_ringSize = 0;
#endif
void ringsForget() { for (auto& set : s_rings) for (Ring& r : set) for (RingSlot& e : r.slot) e.gen = 0; }
Ring* ringFor(u32 self, u32 size, u32 half) {
    if (size < 4 || size > kRing) return nullptr;       // three neighbours must be three slots
    if (half != s_ringHalf) { ringsForget(); s_ringHalf = half; } // the blend weight is the only other operand
    Ring* const set = s_rings[(self >> 4) * 2654435761u >> 26];
    Ring* oldest = set;
    ++s_ringTick;
    for (u32 i = 0; i < kRingWays; ++i) {
        if (set[i].self == self) { set[i].tick = s_ringTick; return &set[i]; }
        if (s_ringTick - set[i].tick > s_ringTick - oldest->tick) oldest = &set[i];
    }
#if defined(RL_NX_PCTEST)
    ++s_ringNew;
#endif
    oldest->self = self; oldest->tick = s_ringTick;
    return oldest;
}
inline void ringPoint(RingSlot& e, const u8* p) {       // the slot now holds this point
    if (e.gen && !memcmp(e.raw, p, 24)) [[likely]] return;
    if (!++s_ringGen) { ringsForget(); s_ringGen = 1; }
    memcpy(e.raw, p, 24); e.gen = s_ringGen;
}

constexpr u32 kMaxPoints = 512, kStrip = 3 + 10 * 14, kSelf = 0x124, kSplit = 8;
struct Trail {
    u8* self = nullptr;
    u32 points = 0, strips = 0;                     // the points visited, strips drawn
    u32 cursor = 0, used = 0;                       // +10C, +110 afterwards
    bool touched = false;                           // +10C and +110 are written at all
    float headFade = 0;                             // +108
    const u8* at[kMaxPoints];                       // the point: in guest memory, or its copy in split
    u8* fadeAt[kMaxPoints];                         // its +18 in guest memory
    u8 split[kSplit][28];
    float fade[kMaxPoints];
    u8 bytes[kMaxPoints * kStrip + 16];             // RL-NX (Stage183): vertices are stored 16 bytes at a time
};
Trail s_trail;

inline u8* vertex(u8* o, uint8x16_t p, u32 s) {         // RL-NX (Stage183): writes 16 bytes, keeps 14
    vst1q_u8(o, p);
    o[12] = u8(s >> 8); o[13] = u8(s);
    return o + 14;
}

// Everything the trail draws and writes, without writing any of it. False: the translated body does this one.
bool trailPlan(u32 self, Trail& t) {
    u8* const s = nativeSpan(self, kSelf, true);
    if (!s) return false;
    const u32 count = ld32be(s + 0xE8), size = ld32be(s + 0xEC), ring = ld32be(s + 0xE0);
    t.self = s; t.points = t.strips = 0; t.touched = false;
    const float lo = konst(kR2 - 0x62E8u), one = konst(kR2 - 0x6304u), dt = konst(kR13 - 0x5028u);
    t.headFade = clampF(bflt(ld32be(s + 0x108)) - dt, lo, one);
    if (!count) return true;
    if (count > kMaxPoints || count > size || size > 0x10000u) return false;
    u32 cursor = ld32be(s + 0xE4) - 1u;
    if (s32(cursor) < 0) cursor = size - 1u;
    if (cursor >= size) return false;
    if (ring & 3u) return false;
    for (u32 i = 0, splits = 0; i < count; ++i) {
        const u32 a = ring + cursor * 28u;
        u8* const p = nativeSpan(a, 28u, true);
        t.at[i] = p; t.fadeAt[i] = p + 0x18;
        if (!p) { // a point across two pages that are apart on the host (every full ring in Yavin has one): word by word
            if (splits == kSplit) return false;
            u8* const copy = t.split[splits++];
            for (u32 k = 0; k < 28; k += 4) {
                const u8* const w = nativeSpan(a + k, 4u, true);
                if (!w || nativeOverlap(w, 4u, s, kSelf)) return false;
                memcpy(copy + k, w, 4);
            }
            t.at[i] = copy; t.fadeAt[i] = nativeSpan(a + 0x18u, 4u, true);
        } else if (nativeOverlap(p, 28u, s, kSelf)) return false;
        if (i + 1 < count) cursor = cursor ? cursor - 1u : size - 1u;
    }
    t.touched = true; t.points = count; t.cursor = cursor; t.used = count;
    for (u32 i = 0; i < count; ++i) t.fade[i] = clampF(bflt(ld32be(t.at[i] + 0x18)) - dt, lo, one);

    const float half = konst(kR2 - 0x62A0u), full = konst(kR2 - 0x629Cu), limit = konst(kR2 - 0x62A8u);
    const float width = bflt(ld32be(s + 0x11C)), grow = bflt(ld32be(s + 0x120)) / float(size);
    const u32 bright = count >> 1;
    float wPrev = one, wNext = one, dimPrev = one;
    // the first segment starts at the ship itself, or at the newest point
    const bool fromPoint = s[0x114] != 0;
    V3 pos = loadV(fromPoint ? t.at[0] : s + 0xF0);
    float fadePrev = fromPoint ? t.fade[0] : bflt(ld32be(s + 0x108));
    // RL-NX (Stage183): the operands of a segment's normals: its own step and heading and those of the segment before
    struct Bend { V3 d, step, heading, dir; };
    Bend now{}, last{};
    const auto normals = [&](const Bend& v, bool first, V3& m1, V3& m2) {
        const V3 a = first ? v.d : unit(blend(v.d, v.step, half)), b = first ? v.heading : unit(blend(v.heading, v.dir, half));
        const V3 c1 = cross(b, a);
        m1 = unit(c1); m2 = unit(cross(a, c1));
    };
    Ring* const memo = ringFor(self, size, fbits(half));
    const u32 newest = s32(ld32be(s + 0xE4) - 1u) < 0 ? size - 1u : ld32be(s + 0xE4) - 1u;
    const auto slot = [&](u32 i) -> RingSlot& { return memo->slot[i <= newest ? newest - i : newest + size - i]; };
    Corners near{};
    bool nearReady = false;                             // the segment before was drawn, so its corners are at hand
    u8* o = t.bytes;
    for (u32 i = fromPoint ? 1 : 0, seg = 0; i < count; ++i, ++seg) {
        const u8* const p = t.at[i];
        const V3 cur = loadV(p);
        last = now;
        now = {{cur.x - pos.x, cur.y - pos.y, cur.z - pos.z}, last.d, loadV(p + 12), last.heading};
        float dim = one;
        if (seg > bright) {
            float k = float(seg - bright) / float(bright);
            k = (one - k) >= 0.0f ? k : one;
            dim = one - k;
        }
        const float fadeCur = bflt(ld32be(p + 0x18));
        const u32 aPrev = fctiwz_(double((full * dimPrev) * fadePrev)) & 0xFFu, aCur = fctiwz_(double((full * dim) * fadeCur)) & 0xFFu;
        // RL-NX (Stage183): more than half of a trail has faded out; the original works out its shape all the same
        if (aPrev | aCur) {
            V3 m1, m2;
            bool kept = false;
            if (memo && i >= 2) {
                RingSlot &e0 = slot(i), &e1 = slot(i - 1), &e2 = slot(i - 2);
                if (!nearReady) { ringPoint(e2, t.at[i - 2]); ringPoint(e1, t.at[i - 1]); } // not looked at yet
                ringPoint(e0, p);
                kept = e0.from[0] == e0.gen && e0.from[1] == e1.gen && e0.from[2] == e2.gen;
                if (kept) [[likely]] { m1 = e0.m1; m2 = e0.m2; }
                else {
                    normals(now, !seg, m1, m2);
                    // the first segment has no bend: its normals are not those this slot will want later
                    if (seg) { e0.m1 = m1; e0.m2 = m2; e0.from[0] = e0.gen; e0.from[1] = e1.gen; e0.from[2] = e2.gen; }
                }
            } else {
                if (memo) { if (i) ringPoint(slot(i - 1), t.at[i - 1]); ringPoint(slot(i), p); }
                normals(now, !seg, m1, m2);
            }
#if defined(RL_NX_PCTEST)
            ++(kept ? s_ringKept : memo ? s_ringMade : s_ringNone);
            if (!memo) s_ringSize = size;
#endif
            if (!nearReady) {                           // the ship's end, or the first to show after some that do not
                V3 n1 = m1, n2 = m2;
                if (seg) normals(last, seg == 1, n1, n2);
                near = corners(pos, n1, n2, double(width * wPrev));
            }
            const Corners far = corners(cur, m1, m2, double(width * wNext));
            const u32 sPrev = aPrev << 3, sCur = aCur << 3;
            o[0] = 0x98; o[1] = 0; o[2] = 10;
            u8* q = o + 3;
            for (u32 k = 0; k < 5; ++k) { q = vertex(q, far.v[k & 3], sCur); q = vertex(q, near.v[k & 3], sPrev); }
            o = q;
            ++t.strips;
            near = far; nearReady = true;
        } else nearReady = false;
        wPrev = wNext;
        const float g = wNext + grow;
        wNext = (limit - g) >= 0.0f ? g : limit;
        dimPrev = dim;
        pos = cur; fadePrev = t.fade[i];
    }
    return true;
}
void trailStore(const Trail& t) {
    for (u32 i = 0; i < t.points; ++i) st32be(t.fadeAt[i], fbits(t.fade[i]));
    st32be(t.self + 0x108, fbits(t.headFade));
    if (t.touched) { st32be(t.self + 0x10C, t.cursor); st32be(t.self + 0x110, t.used); }
    t.self[0x116] = t.strips ? 0 : u8(t.self[0x116] + 1);
}
// true: the original reaches its GX setup (it needs a point to draw to)
inline bool trailDraws(const Trail& t) { return t.points > (t.self[0x114] ? 1u : 0u); }

void call(Ctx& c, void (*f)(Ctx&), u32 lr, u32 r3 = 0, u32 r4 = 0, u32 r5 = 0, u32 r6 = 0, u32 r7 = 0, u32 r8 = 0, u32 r9 = 0) {
    c.r[3] = r3; c.r[4] = r4; c.r[5] = r5; c.r[6] = r6; c.r[7] = r7; c.r[8] = r8; c.r[9] = r9; c.lr = lr;
    f(c);
}
void trailDraw(Ctx& c, const Trail& t) {
    const u32 sp = c.r[1], lr = c.lr, fp = sp - 0x1C0u;
    wr32(sp + 4, lr); wr32(fp, sp);                 // the original's frame: its callees store below it
    c.r[1] = fp;
    call(c, f_7FD33BDC, 0x7FC7B3BCu, rd32(kR13 - 0x4BA0u));
    call(c, f_80036468, 0x7FC7B3D4u, 0, 15, 15, 15, 12);
    call(c, f_8003656C, 0x7FC7B3F0u, 0, 0, 0, 0, 1, 0);
    call(c, f_800364E8, 0x7FC7B408u, 0, 7, 7, 7, 5);
    call(c, f_8003662C, 0x7FC7B424u, 0, 0, 0, 0, 1, 0);
    call(c, f_80036AEC, 0x7FC7B438u, 0, 0xFF, 0xFF, 4);
    wr32(fp + 0x10, rd32(kR13 - 0x7280u));
    call(c, f_80034614, 0x7FC7B44Cu, 4, fp + 0x10);
    call(c, f_800347C8, 0x7FC7B46Cu, 4, 1, 1, 0, 0, 2, 1);
    call(c, f_80036A18, 0x7FC7B484u, 7, 0, 0, 7, 0);
    call(c, f_80036F74, 0x7FC7B498u, 1, 4, 5, 0);
    call(c, f_800370F8, 0x7FC7B4A8u, 1, 3, 0);
    call(c, f_80037170, 0x7FC7B4B0u, 1);
    call(c, f_8003477C, 0x7FC7B4B8u, 1);
    call(c, f_80036C8C, 0x7FC7B4C0u, 1);
    call(c, f_80032AA4, 0x7FC7B4C8u, 0);
    call(c, f_800322F4, 0x7FC7B4CCu);
    call(c, f_80031E54, 0x7FC7B4D8u, 9, 1);
    call(c, f_80031E54, 0x7FC7B4E4u, 11, 1);
    call(c, f_80032340, 0x7FC7B4FCu, 0, 9, 1, 4, 0);
    call(c, f_80032340, 0x7FC7B514u, 0, 11, 0, 0, 0);
    call(c, f_800333A4, 0x7FC7B51Cu, 0);
    call(c, f_8003777C, 0x7FC7B52Cu, rd32(kR13 - 0x5020u) + 0x74u, 0);
    call(c, f_8003785C, 0x7FC7B534u, 0);
    call(c, f_80036920, 0x7FC7B544u, 0, 1, 0);
    if (t.strips) {
        // GXBegin sends the state that changed, then the strip's three header bytes. With nothing changed afterwards it
        // sends only those three, so the other strips go with theirs in one piece.
        call(c, f_80033130, 0x7FC7B8E0u, 0x98, 0, 10);
        const u32 gx = rd32(kGx);
        if (!rd32(gx) && !rd32(gx + 0x4F0u)) gxNativeFifoAppend(t.bytes + 3, t.strips * kStrip - 3);
        else for (u32 i = 0; i < t.strips; ++i) {
            if (i) call(c, f_80033130, 0x7FC7B8E0u, 0x98, 0, 10);
            gxNativeFifoAppend(t.bytes + i * kStrip + 3, kStrip - 3);
        }
    }
    call(c, f_80036920, 0x7FC7BB0Cu, 0, 0, 0);
    c.r[1] = sp; c.lr = lr;
}

#if defined(RL_NX_PCTEST)
// The translated body runs; the plan must predict its memory and its strips. Its GX setup is compared with trailDraw's: two
// trails in a row send the same setup, whichever way each went.
void trailVerify(Ctx& c) {
    static std::vector<u8> got, setup[2][2];         // [comes straight after another trail][native]
    static u32 lastPos = ~0u, lastPending = 0, turn = 0, setups = 0, setupBad = 0;
    static u32 camera[2][2][12];
    Trail& t = s_trail;
    if (!trailPlan(c.r[3], t)) { if (++s_vTrail.given < 12) { const u32 o = c.r[3]; logf("yavin", "trail given back: %08X ring %08X head %u count %u size %u", o, rd32(o + 0xE0), rd32(o + 0xE4), rd32(o + 0xE8), rd32(o + 0xEC)); } f_7FC7B278_orig(c); return; }
    u32 pending, pos = gxPcTapPos(pending);
    const bool draws = trailDraws(t), follows = pos == lastPos && pending == lastPending, native = (turn++ ^ g_pcFrame) & 1;
    const u8 misses = t.strips ? 0 : u8(t.self[0x116] + 1);
    if (native) { trailStore(t); if (draws) trailDraw(c, t); } else f_7FC7B278_orig(c);
    gxPcTapRead(pos, pending, got);
    bool ok = t.self[0x116] == misses && ld32be(t.self + 0x108) == fbits(t.headFade);
    for (u32 i = 0; i < t.points; ++i) ok &= ld32be(t.fadeAt[i]) == fbits(t.fade[i]);
    if (t.touched) ok &= ld32be(t.self + 0x10C) == t.cursor && ld32be(t.self + 0x110) == t.used;
    const u32 n = t.strips * kStrip;
    size_t at = 0;
    if (n) {
        while (at + n <= got.size() && memcmp(got.data() + at, t.bytes, n)) ++at;
        ok &= at + n <= got.size();
    }
    static u32 segments = 0, most = 0;
    segments += t.strips; if (t.strips > most) most = t.strips;
    if (!native) { s_vTrail.add(ok); if (s_vTrail.runs % 200 == 0 || s_vTrail.runs < 4) logf("yavin", "trails: %u strips so far, longest %u; normals %u kept, %u made, %u outside (size %u); %u rings placed", segments, most, s_ringKept, s_ringMade, s_ringNone, s_ringSize, s_ringNew); }
    if (n && ok) {
        got.erase(got.begin() + long(at), got.begin() + long(at + n)); // what is left: the setup and the tail
        // GX leaves out state it has already sent, so only trails in the same place of the frame's order are comparable
        for (u32 i = 0; i < 12; ++i) camera[follows][native][i] = rd32(rd32(kR13 - 0x5020u) + 0x74u + 4 * i); // sent with the setup
        const std::vector<u8>& other = setup[follows][!native];
        setup[follows][native] = got;
        if (follows && !other.empty() && !memcmp(camera[1][0], camera[1][1], 48)) {
            if (got != other && ++setupBad <= 8) {
                size_t d = 0; while (d < got.size() && d < other.size() && got[d] == other[d]) ++d;
                logf("yavin", "trail setup DIFFERS: %s %u bytes, other way %u, first at %u", native ? "native" : "game", u32(got.size()), u32(other.size()), u32(d));
            }
            if (++setups % 1000 == 0) logf("yavin", "trail setup: %u pairs, %u differ (%u bytes, %u strips)", setups, setupBad, u32(got.size()), t.strips);
        }
        lastPos = gxPcTapPos(lastPending);
    }
}
#endif

// ---- collision tree -----------------------------------------------------------------------------------------------------
// 7FCA522C(set, origin, dir, &len, sphere, out, hit, node, f1 radius, f2 half size, [sp+8] centre): a segment against a
// quadtree. A node is four child pointers (+4) or a leaf (+0 zero: +1 count, +4 u16 list) of 28-byte placed objects. Nearly every
// box test misses, and a miss leaves nothing behind but stack scratch, so those run here. An object whose box is hit goes to
// the translated body as a leaf of one entry.
struct Sweep {
    u8* M; Ctx& c;
    u32 set, origin, dir, len, sphere, out, hit;
    float radius, halfF, halfNode, o[3], d[3], s[3];
    u32 lenBits;
    bool flat;                                      // a component of the movement is zero (or not a number)

    void reload() { // the length shrinks with every hit
        lenBits = rd32F(M, len);
        flat = false;
        for (int i = 0; i < 3; ++i) { s[i] = d[i] * bflt(lenBits); flat |= !(s[i] < 0.0f || s[i] > 0.0f); }
    }
    // 7FCA8BD0 and 7FCA8114 up to their first write: does the segment miss the box?
    bool misses(const float* lo, const float* hi) const {
        float size[3], p[3], e[3];
        for (int i = 0; i < 3; ++i) { size[i] = hi[i] - lo[i]; p[i] = o[i] - fmaF(size[i], halfF, lo[i]); e[i] = radius + halfF * size[i]; }
        if (flat) [[unlikely]] return missesFlat(p, e);
        float in = 0.0f, stop = 1.0f;
#ifdef __SWITCH__
        const float pp[4] = {p[0], p[1], p[2], p[2]}, ee[4] = {e[0], e[1], e[2], e[2]}, ss[4] = {s[0], s[1], s[2], s[2]};
        const float32x4_t vp = vld1q_f32(pp), ve = vld1q_f32(ee), vs = vld1q_f32(ss);
        const float32x4_t t1 = vdivq_f32(vsubq_f32(ve, vp), vs), t2 = vdivq_f32(vsubq_f32(vnegq_f32(ve), vp), vs);
        const uint32x4_t back = vcltzq_f32(vs);
        const float32x4_t enter = vbslq_f32(back, t1, t2), leave = vbslq_f32(back, t2, t1);
        const float a = vmaxvq_f32(enter), b = vminvq_f32(leave);
        if (a > in) in = a;
        if (b < stop) stop = b;
#else
        for (int i = 0; i < 3; ++i) {
            const float t1 = (e[i] - p[i]) / s[i], t2 = (-e[i] - p[i]) / s[i];
            const float a = s[i] < 0.0f ? t1 : t2, b = s[i] < 0.0f ? t2 : t1;
            if (a > in) in = a;
            if (b < stop) stop = b;
        }
#endif
        return in > stop; // every entry against every exit: what the original's axis order comes to
    }
    bool missesFlat(const float* p, const float* e) const {
        float in = 0.0f, stop = 1.0f;
        for (int i = 0; i < 3; ++i) {
            if (s[i] == 0.0f) { if (!(p[i] <= e[i] && p[i] >= -e[i])) return true; continue; }
            const float t1 = (e[i] - p[i]) / s[i], t2 = (-e[i] - p[i]) / s[i];
            if (s[i] < 0.0f) { if (t1 > stop) return true; if (t1 > in) in = t1; if (t2 < in) return true; if (t2 < stop) stop = t2; }
            else { if (t1 < in) return true; if (t1 < stop) stop = t1; if (t2 > stop) return true; if (t2 > in) in = t2; }
        }
        return false;
    }
    void leaf(u32 node, float h, u32 centre) {
        const u32 objects = rd32F(M, set + 0x18u), kinds = rd32F(M, set + 0x1Cu), list = rd32F(M, node + 4u);
        for (u32 i = 0; i < rd8F(M, node + 1u); ++i) {
            const u32 object = objects + rd16F(M, list + 2u * i) * 28u;
            const u32 kind = kinds + rd8F(M, object + 0x16u) * 24u;
            // Both fine tests (7FCABC78, 7FCABF08) start with this and answer no; the original comes to it only after the
            // box, a matrix and two transforms. None of Yavin's scattered objects has a mesh.
            const u32 model = rd32F(M, kind), mesh = model ? rd32F(M, model + 0x18u) : 0u;
            if (!mesh || !rd32F(M, mesh + 0x1Cu)) continue;
            const float r = bflt(rd32F(M, kind + 0x10u));
            float lo[3], hi[3];
            for (int k = 0; k < 3; ++k) { const float v = bflt(rd32F(M, object + 4u * u32(k))); lo[k] = v - r; hi[k] = r + v; }
            if (misses(lo, hi)) [[likely]] continue;
            one(list + 2u * i, h, centre);
        }
    }
    void one(u32 entry, float h, u32 centre) {
#if defined(RL_NX_PCTEST)
        static u32 n = 0;
        if (verifying() && (++n < 3 || n % 20000 == 0)) logf("yavin", "tree: %u object boxes hit", n); // coverage
#endif
        const u32 sp = c.r[1], lr = c.lr, fp = sp - 0x30u;
        wr32S(M, fp, sp); wr32S(M, fp + 8u, centre);
        wr32S(M, fp + 0x20u, 0x00010000u); wr32S(M, fp + 0x24u, entry); // a leaf with this entry alone
        c.r[1] = fp;
        c.r[3] = set; c.r[4] = origin; c.r[5] = dir; c.r[6] = len; c.r[7] = sphere; c.r[8] = out; c.r[9] = hit; c.r[10] = fp + 0x20u;
        c.f[1] = c.ps1[1] = double(radius); c.f[2] = c.ps1[2] = double(h);
        f_7FCA522C_orig(c);
        c.r[1] = sp; c.lr = lr;
        reload();
    }
    void walk(u32 node, float h, float cx, float cz, u32 centre) {
        if (!node) return;
        if (!rd8F(M, node)) { leaf(node, h, centre); return; }
        const float q = halfNode * h;
        for (u32 i = 0; i < 4; ++i) {
            const float x = i < 2 ? cx + q : cx - q, z = i & 1 ? cz - q : cz + q, l = bflt(lenBits);
            const float lo[3] = {x - q, o[1] - l, z - q}, hi[3] = {x + q, o[1] + l, z + q};
            if (misses(lo, hi)) continue;
            if (radius != 0.0f && !boxHit(lo, hi)) continue; // a thick segment has a finer test after the box
            walk(rd32F(M, node + 4u + 4u * i), q, x, z, centre);
        }
    }
    bool boxHit(const float* lo, const float* hi) {
        const u32 sp = c.r[1], lr = c.lr, fp = sp - 0xA0u;
        wr32S(M, fp, sp);
        for (u32 k = 0; k < 3; ++k) { wr32S(M, fp + 0x10u + 4u * k, fbits(lo[k])); wr32S(M, fp + 0x20u + 4u * k, fbits(hi[k])); }
        c.r[1] = fp;
        c.r[3] = origin; c.r[4] = dir; c.r[5] = fp + 0x10u; c.r[6] = fp + 0x20u; c.r[7] = fp + 0x30u;
        c.f[1] = c.ps1[1] = double(bflt(lenBits)); c.f[2] = c.ps1[2] = double(radius);
        f_7FCA8114(c);
        c.r[1] = sp; c.lr = lr;
        return (c.r[3] & 0xFFu) != 0;
    }
};
bool treeWalk(Ctx& c) {
    u8* const M = memBase();
    const u32 sp = c.r[1];
    Sweep w{M, c, c.r[3], c.r[4], c.r[5], c.r[6], c.r[7], c.r[8], c.r[9], float(c.f[1]), konst(kR2 - 0x5A30u), konst(kR2 - 0x5A68u), {}, {}, {}, 0, false};
    const float h = float(c.f[2]), zero = konst(kR2 - 0x5A3Cu), one = konst(kR2 - 0x5A34u);
    if (zero != 0.0f || one != 1.0f || !(w.radius >= 0.0f)) return false;
    bool finite = true;
    for (int i = 0; i < 3; ++i) {
        w.o[i] = bflt(rd32F(M, w.origin + 4u * u32(i))); w.d[i] = bflt(rd32F(M, w.dir + 4u * u32(i)));
        finite &= __builtin_isfinite(w.o[i]) && __builtin_isfinite(w.d[i]);
    }
    w.reload();
    if (!finite || !__builtin_isfinite(bflt(w.lenBits))) return false;
    const u32 centre = rd32S(M, sp + 8u), node = c.r[10];
    const bool inner = node && rd8F(M, node);
    w.walk(node, h, inner ? bflt(rd32F(M, centre)) : 0.0f, inner ? bflt(rd32F(M, centre + 8u)) : 0.0f, centre);
    return true;
}

// ---- GX senders ---------------------------------------------------------------------------------------------------------
constexpr u32 kMtxBytes = 53 + 53 + 41;
struct Matrix { u8 bytes[kMtxBytes]; u32 normal[9]; float f1, p1, f2, p2; };
inline void put(u8*& o, u32 v) { st32be(o, v); o += 4; }
inline void head(u8*& o, u32 count, u32 reg) { o[0] = 0x10; o[1] = u8(count >> 8); o[2] = u8(count); o[3] = u8(reg >> 8); o[4] = u8(reg); o += 5; }
// 7FD2731C: position matrix 0, texture matrix 30 (without the translation) and normal matrix 0 from one 3x4 matrix
void matrixPlan(const u8* m, Matrix& r, float zero) {
    u32 v[12];
    for (u32 i = 0; i < 12; ++i) v[i] = ld32be(m + 4 * i);
    const float x = bflt(v[0]), y = bflt(v[4]), z = bflt(v[8]);
    const float k = frsqrteF(fmaF(z, z, fmaF(y, y, x * x)));
    u8* o = r.bytes;
    head(o, 11, 0x000);
    for (u32 i = 0; i < 12; ++i) put(o, v[i]);
    head(o, 11, 0x078);
    for (u32 i = 0; i < 12; ++i) put(o, i % 4 == 3 ? fbits(zero) : v[i]);
    head(o, 8, 0x400);
    for (u32 i = 0, n = 0; i < 12; ++i) if (i % 4 != 3) { r.normal[n] = fbits(bflt(v[i]) * k); put(o, r.normal[n++]); }
    r.f1 = bflt(r.normal[2]); r.p1 = bflt(v[3]) * k; r.f2 = bflt(r.normal[3]); r.p2 = bflt(r.normal[4]); // what the original leaves in f1, f2
}

// ---- repeated models ----------------------------------------------------------------------------------------------------
// RL-NX (Stage184): nine in ten scattered objects show the same model as the one before, and each went through the whole model
// pass again (about 8,000 cycles for 290 bytes). In such a repeat only the matrix, the colour and the choice of lights can
// change: everything else the pass reads is what the pass before it left behind. So the first two objects of a row go through
// the game's code; the bytes of the second (same lights and sort as the first) are the template, and the others are the template with their own matrix and colour.
//
// The template is used only if the same model gave the same template (compared byte for byte, without matrix and colour) for
// other objects before, nothing else ran since (a safepoint may run guest code), exactly the same lights reach the object, and
// colour and alpha are of the same sort (all 255 or not: the material is set up differently). Anything else goes to the game.
struct Repeat {
    static constexpr u32 kHead = 15, kFixed = kHead + kMtxBytes, kMax = 480, kUnknown = 0xFFFFu, kProof = 2;
    static constexpr u32 kNormal = 0x7FE05C30u, kColour = 0x7FE05E50u, kEntries = 0xE0002074u, kLights = 0x7FE05FE8u;
    static constexpr u32 kLightState = kR13 - 19460u, kLightScale = kR2 - 15612u;
    struct Memo { u32 model = 0, size = 0, colourAt = kUnknown, proof = 0; u8 bytes[kMax]; };
    Memo memos[64];
    // the row: the last model drawn, and what its pass left
    u32 model = 0, sort = 0, rgba = 0, entries = 0, blocks = 0;
    u64 safe = 0;
    bool enabled = false, live = false, ready = false, tapping = false;
    const Memo* memo = nullptr;
    u32 tapAt = 0, tapPending = 0, colourBefore = 0;
    float centre[4], zero = 0.0f;                   // the model's sphere
    alignas(16) float lx[256], ly[256], lz[256], reach[256];
    u8 lit[64];                                     // four lights each: which of them reach the last object
    u8 out[4096]; u32 used = 0;                     // objects not handed to the pipe yet
#if defined(RL_NX_PCTEST)
    u32 quick = 0, slow = 0, otherLights = 0, otherSort = 0, unproven = 0, noColour = 0, lightsSeen = 0;
    bool foretold = false; std::vector<u8> want, seen;
    void foretell(u32 mdl, u32 colour); void compare(u32 mdl);
#endif

    static u32 sortOf(u32 c) { return ((c >> 8) == 0xFFFFFFu ? 1u : 0u) | ((c & 0xFFu) == 0xFFu ? 2u : 0u); }
    static void colourPacket(u8* o, u32 c) {        // 800367D4: TEV colour register 0
        o[0] = o[5] = 0x61;
        st32be(o + 1, 0xE0800000u | (c & 0xFFu) << 12 | c >> 24);
        st32be(o + 6, 0xE1800000u | (c >> 16 & 0xFFu) << 12 | (c >> 8 & 0xFFu));
    }
    void begin() { enabled = on(16) && !g_oracleIo && gxNativeFifoReady(); live = false; used = 0; zero = konst(0x800A0000u - 0x5540u); }
    void flush() { if (used) { gxNativeFifoAppend(out, used); used = 0; } }

    // the lights that the pass would test (7FD2F26C), with their squared reach for this model
    bool takeLights() {
        u8* const M = memBase();
        const s32 count = s32(rd32S(M, kLightState + 52u)), limit = s32(rd32S(M, kLightState + 24u));
        if (count < 0 || count > 256 || limit < 1 || limit > 8) return false;
        const u32 filter = rd32S(M, kLightState);
        const float scale = bflt(rd32S(M, kLightScale));
        u32 n = 0;
        for (s32 i = 0; i < count; ++i) {
            const u32 r = kLights + 80u * rd8F(M, kLights + 20508u + u32(i)) + 28u;
            if (!(rd32F(M, r + 8u) & filter)) continue;
            const u32 type = rd32F(M, r);
            if (type != 2u && type != 3u) continue; // 1 reaches everything
            const float far = centre[3] + scale * bflt(rd32F(M, r + 64u));
            lx[n] = bflt(rd32F(M, r + 28u)); ly[n] = bflt(rd32F(M, r + 32u)); lz[n] = bflt(rd32F(M, r + 36u)); reach[n++] = far * far;
        }
        for (; n & 3u; ++n) { lx[n] = ly[n] = lz[n] = 0.0f; reach[n] = -1.0f; }
        blocks = n / 4u;
        return true;
    }
    // Do the same lights reach an object with this matrix? keep: take them down instead.
    bool sameLights(const u8* m, bool keep) {
        const float32x4_t v = {centre[0], centre[1], centre[2], 1.0f};
        const auto at = [&](u32 row) { return vaddvq_f32(vmulq_f32(vreinterpretq_f32_u8(vrev32q_u8(vld1q_u8(m + 16u * row))), v)); }; // hle_PSMTXMultVec
        const float32x4_t x = vdupq_n_f32(at(0)), y = vdupq_n_f32(at(1)), z = vdupq_n_f32(at(2));
        for (u32 b = 0; b < blocks; ++b) {
            const float32x4_t dx = vsubq_f32(x, vld1q_f32(lx + 4 * b)), dy = vsubq_f32(y, vld1q_f32(ly + 4 * b)), dz = vsubq_f32(z, vld1q_f32(lz + 4 * b));
            const float32x4_t d = vaddq_f32(vfmaq_f32(vmulq_f32(dx, dx), dz, dz), vmulq_f32(dy, dy));
            const u8 mask = u8(vaddvq_u32(vbicq_u32(uint32x4_t{1, 2, 4, 8}, vcgeq_f32(d, vld1q_f32(reach + 4 * b)))));
            if (keep) lit[b] = mask; else if (lit[b] != mask) return false;
        }
        return true;
    }
    // true: this object is done (its bytes wait in `out`)
    bool draw(u32 mdl, u32 matrix, u32 colour) {
        if (!enabled || !live || mdl != model || g_irqPending || safe != g_safepoints) return false;
        const bool changed = colour != rgba, sorted = sortOf(colour) == sort;
        if (!ready || !sorted || (changed && memo->colourAt == kUnknown)) {
#if defined(RL_NX_PCTEST)
            ++(!ready ? unproven : !sorted ? otherSort : noColour);
#endif
            return false;
        }
        const u8* const m = nativeSpan(matrix, 48u, false);
        u8* const normal = nativeSpan(kNormal, 36u, true);
        if (!m || !normal) [[unlikely]] return false;
        if (!sameLights(m, false)) {
#if defined(RL_NX_PCTEST)
            ++otherLights;
#endif
            return false;
        }
#if defined(RL_NX_PCTEST)
        if (verifying()) { flush(); }
#endif
        if (used + kMax + 10u > sizeof out) flush();
        Matrix r;
        matrixPlan(m, r, zero);
        u8* o = out + used;
        memcpy(o, memo->bytes, kHead); memcpy(o + kHead, r.bytes, kMtxBytes); o += kFixed;
        const u32 split = changed ? memo->colourAt : memo->size;
        memcpy(o, memo->bytes + kFixed, split - kFixed); o += split - kFixed;
        if (changed) { colourPacket(o, colour); o += 10; memcpy(o, memo->bytes + split, memo->size - split); o += memo->size - split; }
#if defined(RL_NX_PCTEST)
        if (verifying()) { want.assign(out, o); foretell(mdl, colour); for (u32 i = 0; i < 9; ++i) st32be(seen.data() + (kNormal - 0x7FE05C18u) + 4 * i, r.normal[i]); foretold = true; return false; }
        ++quick;
#endif
        used = u32(o - out);
        u8* const M = memBase();
        for (u32 i = 0; i < 9; ++i) st32be(normal + 4 * i, r.normal[i]);
        wr32F(M, mdl + 0x0Cu, colour);              // 7FC10958
        if (changed) { wr32F(M, kColour, colour); rgba = colour; }
        for (u32 i = 0; i < entries; ++i) wr8F(M, kEntries + 8u * i + 4u, colour);
        return true;
    }
    // around the game's own pass
    void before(u32 mdl) {
        flush();
        tapping = enabled && live && mdl == model && safe == g_safepoints;
        safe = g_safepoints;
        if (tapping) { colourBefore = rd32(kColour); tapAt = gxTapPos(tapPending); }
    }
    void after(u32 mdl, u32 matrix, u32 colour) {
#if defined(RL_NX_PCTEST)
        ++slow;
        if (foretold) { foretold = false; if (safe == g_safepoints) compare(mdl); }
#endif
        live = enabled && safe == g_safepoints;
        ready = false;
        if (!live) return;
        u8* const M = memBase();
        const u8* const m = nativeSpan(matrix, 48u, false);
        const u32 hold = mdl ? rd32F(M, mdl + 8u) : 0u, mesh = hold ? rd32F(M, hold) : 0u;
        if (!mesh || !rd16F(M, mesh + 0x26u)) { live = false; return; } // nothing to draw
        if (!tapping) {                             // the first of a row
            model = mdl;
            const u32 sphere = rd32F(M, mesh + 0x10u);
            for (u32 i = 0; i < 4; ++i) centre[i] = bflt(rd32F(M, sphere + 4u * i));
            if (!takeLights()) { live = false; return; }
        }
        // A template may only come from an object of the same sort under the same lights as the one before it: otherwise it
        // holds the commands of that change as well, and every copy would send them again.
        const bool steady = tapping && m && sortOf(colour) == sort && sameLights(m, false);
        sort = sortOf(colour);
        if (m) sameLights(m, true); else live = false;
        if (!steady) return;
        u8 b[kMax + 16u];
        u32 n = gxTapRead(tapAt, tapPending, b, sizeof b), at = kUnknown;
        if (n < kFixed || rd32(kColour) != colour) return;
        Matrix r;
        matrixPlan(m, r, zero);
        if (b[0] != 0x08 || b[1] != 0x30 || b[6] != 0x10 || memcmp(b + kHead, r.bytes, kMtxBytes)) return;
        if (colourBefore != colour) {               // take the colour packet out
            u8 p[10]; colourPacket(p, colour);
            u32 found = 0;
            for (u32 i = kFixed; i + 10u <= n; ++i) if (b[i] == 0x61 && !memcmp(b + i, p, 10)) { at = i; ++found; }
            if (found != 1) return;
            memmove(b + at, b + at + 10, n - at - 10); n -= 10;
        }
        if (n > kMax) return;
        memset(b + kHead, 0, kMtxBytes);
        Memo& k = memos[mdl * 2654435761u >> 26];
        if (k.model == mdl && k.size == n && !memcmp(k.bytes, b, n) && (at == kUnknown || k.colourAt == kUnknown || at == k.colourAt)) ++k.proof;
        else { k.model = mdl; k.size = n; k.colourAt = kUnknown; k.proof = 0; memcpy(k.bytes, b, n); }
        if (at != kUnknown) k.colourAt = at;
        if (k.proof < kProof) return;
        // how many entries the model's longest list left in the locked cache
        const u32 a = rd32F(M, mesh + 4u), z = rd32F(M, mesh + 8u);
        if (!a == !z) return;                       // two passes that draw: not one template
        entries = 0;
        for (u32 g = a ? a : z; g; g = rd32F(M, g))
            for (u32 s = rd32F(M, g + 4u); s; s = rd32F(M, s)) {
                u32 e = 0;
                for (u32 q = rd32F(M, s + 8u); q; q = rd32F(M, q)) ++e;
                if (e > entries) entries = e;
            }
        memo = &k; rgba = colour; ready = true;
    }
    void end() {
        flush(); live = false;
#if defined(RL_NX_PCTEST)
        static u32 calls = 0;
        if (++calls % 1000 == 0) logf("yavin", "repeats: %u quick, %u through the game (%u no template, %u colour sort, %u colour place, %u lights), %u lights tested", quick, slow, unproven, otherSort, noColour, otherLights, blocks * 4);
#endif
    }
} s_repeat;
#if defined(RL_NX_PCTEST)
Tally s_vRepeat{"repeats", 50000};
// the guest memory a pass may touch: 7FE05C18 (matrix setup .. light cache), the light state, the GX library's state, the
// material state, the list in the locked cache, the model's colour
struct Span { u32 at, size; };
void repeatSpans(u32 mdl, Span (&s)[6]) {
    s[0] = {0x7FE05C18u, 0x3F0u}; s[1] = {Repeat::kLightState, 56u}; s[2] = {rd32(kGx), 0x500u};
    s[3] = {rd32(kR13 - 0x4B98u), 0x100u}; s[4] = {Repeat::kEntries, 0x80u}; s[5] = {mdl + 8u, 8u};
}
void Repeat::foretell(u32 mdl, u32 colour) {
    Span s[6]; repeatSpans(mdl, s); seen.clear();
    for (const Span& k : s) for (u32 i = 0; i < k.size; ++i) seen.push_back(u8(rd8(k.at + i)));
    st32be(seen.data() + (kColour - s[0].at), colour);
    u8* const list = seen.data() + s[0].size + s[1].size + s[2].size + s[3].size;
    for (u32 i = 0; i < entries && i < 16; ++i) list[8 * i + 4] = u8(colour);
    st32be(list + s[4].size + 4, colour);
}
void Repeat::compare(u32 mdl) {
    static std::vector<u8> got;
    gxPcTapRead(tapAt, tapPending, got);
    bool ok = got == want;
    if (!ok) {
        size_t d = 0; while (d < got.size() && d < want.size() && got[d] == want[d]) ++d;
        std::vector<u8> x(got.begin() + d, got.begin() + (got.size() < d + 24 ? got.size() : d + 24)), y(want.begin() + d, want.begin() + (want.size() < d + 24 ? want.size() : d + 24));
        char t[160]; int k = 0; for (u8 v : x) k += snprintf(t + k, 4, "%02x", v); k += snprintf(t + k, 9, " ours "); for (u8 v : y) k += snprintf(t + k, 4, "%02x", v);
        logf("yavin", "repeats: byte %zu of %zu (ours %zu, FIFO at %08X, was %08X): game %s", d, got.size(), want.size(), gxPiRead(0x14), tapAt, t);
    }
    Span s[6]; repeatSpans(mdl, s);
    u32 n = 0;
    for (const Span& k : s) for (u32 i = 0; i < k.size; ++i, ++n) if (seen[n] != u8(rd8(k.at + i))) { if (ok) logf("yavin", "repeats: memory %08X: %02X, the game has %02X", k.at + i, seen[n], rd8(k.at + i)); ok = false; }
    s_vRepeat.add(ok);
}
#endif

// ---- scattered objects --------------------------------------------------------------------------------------------------
// RL-NX (Stage183): 7FCA3DC4(set, view): the bushes, rocks and trees of a map, 28-byte records (+0 position, +C three rows of
// signed bytes, +15 size, +16 kind, +17 in use, +18 bit 0 small, +19 colour) at set+18, kinds of 24 bytes (four models, +10
// radius, +14 models in use) at set+1C. Nine in ten are out of sight (Yavin tests about 4,800 a frame and draws 500), so four at a time are tested; the rest go
// one by one through the original's fade, detail level and blend, and through its own colour and draw calls.
struct Scatter {
    u8* M; Ctx& c;
    u32 set, fp;
    float m[12];                                    // view +74: rows across, up, depth (negative ahead)
    float unitSize, farBig, farSmall, limitX, limitY; // 1/255-like size step, the two ranges, the screen's edges
    float smallAlpha, smallGrow, one, byteScale, fadeSpan, fadeTop, lod, lodNear, lodFar, lodLag, blendSpan;

    float k(u32 off) const { return bflt(rd32S(M, kR2 + off)); }
    static float row(const float* r, float x, float y, float z) { return r[3] + (r[2] * z + (r[0] * x + r[1] * y)); }
    static float32x4_t row(const float* r, float32x4_t x, float32x4_t y, float32x4_t z) {
        return vaddq_f32(vdupq_n_f32(r[3]), vaddq_f32(vmulq_n_f32(z, r[2]), vaddq_f32(vmulq_n_f32(x, r[0]), vmulq_n_f32(y, r[1]))));
    }
    // |the edge nearest the middle / depth| beyond the limit?
    static uint32x4_t outside(float32x4_t a, float32x4_t r, float32x4_t depth, float limit) {
        const float32x4_t zero = vdupq_n_f32(0.0f), less = vsubq_f32(a, r), more = vaddq_f32(a, r);
        const float32x4_t right = vbslq_f32(vcltq_f32(less, zero), zero, less), left = vbslq_f32(vcgtq_f32(more, zero), zero, more);
        return vcgtq_f32(vabsq_f32(vdivq_f32(vbslq_f32(vcgtq_f32(a, zero), right, left), depth)), vdupq_n_f32(limit));
    }
    // bit i: record i of these four is to be drawn
    u32 seen(const u8* q, u32 kinds) const {
        float r[4], range[4]; u32 used[4], any = 0;
        for (u32 i = 0; i < 4; ++i) {
            const u8* const p = q + 28u * i;
            used[i] = p[0x17] ? ~0u : 0u; any |= used[i];
            r[i] = p[0x17] ? (unitSize * float(p[0x15])) * bflt(rd32F(M, kinds + p[0x16] * 24u + 0x10u)) : 0.0f;
            range[i] = p[0x18] & 1 ? farSmall : farBig;
        }
        if (!any) return 0;
        const auto load = [&](u32 i) { return vreinterpretq_f32_u8(vrev32q_u8(vld1q_u8(q + 28u * i))); };
        const float32x4x2_t a = vzipq_f32(load(0), load(2)), b = vzipq_f32(load(1), load(3));
        const float32x4x2_t xy = vzipq_f32(a.val[0], b.val[0]);
        const float32x4_t x = xy.val[0], y = xy.val[1], z = vzipq_f32(a.val[1], b.val[1]).val[0];
        const float32x4_t size = {r[0], r[1], r[2], r[3]}, limit = {range[0], range[1], range[2], range[3]};
        const uint32x4_t on = {used[0], used[1], used[2], used[3]};
        const float32x4_t depth = row(m + 8, x, y, z);
        // a comparison with "not a number" is false, and each keeps the object exactly when the original does
        uint32x4_t keep = vandq_u32(on, vcgtq_f32(depth, limit));
        keep = vbicq_u32(keep, vorrq_u32(vcgeq_f32(depth, size), vcltq_f32(depth, vsubq_f32(limit, size))));
        if (!vmaxvq_u32(keep)) [[likely]] return 0;
        keep = vbicq_u32(keep, outside(row(m, x, y, z), size, depth, limitX));
        keep = vbicq_u32(keep, outside(row(m + 4, x, y, z), size, depth, limitY));
        return vaddvq_u32(vandq_u32(keep, uint32x4_t{1, 2, 4, 8}));
    }
    // one model: its colour, then its two passes
    void model(u32 kind, s32 level, u32 rec, u32 alpha, float part) {
        const u32 slot = kind * 24u + 4u * u32(level), shown = rd32F(M, rd32F(M, set + 0x1Cu) + slot);
        c.r[3] = shown;
        c.r[4] = rd8F(M, rec + 0x19u); c.r[5] = rd8F(M, rec + 0x1Au); c.r[6] = rd8F(M, rec + 0x1Bu);
        c.r[7] = fctiwz_(double(float(alpha) * part));
        const u32 colour = c.r[4] << 24 | c.r[5] << 16 | c.r[6] << 8 | (c.r[7] & 0xFFu);
        if (s_repeat.draw(shown, fp + 0x38u, colour)) return; // RL-NX (Stage184)
        s_repeat.before(shown);
        c.lr = 0x7FCA449Cu;
        f_7FC10958(c);
        for (u32 pass = 0; pass < 2; ++pass) {
            c.r[3] = rd32F(M, rd32F(M, set + 0x1Cu) + slot); c.r[4] = fp + 0x38u; c.r[5] = pass; c.r[6] = 0x00020080u;
            c.lr = pass ? 0x7FCA44CCu : 0x7FCA44B4u;
            f_7FC12164(c);
        }
        s_repeat.after(shown, fp + 0x38u, colour);
    }
    u32 record(u32 i) const { return rd32F(M, set + 0x18u) + 28u * i; } // asked again after every guest call, like the original
    void draw(u32 i) {
        const u32 rec = record(i), kind = rd8F(M, rec + 0x16u);
        const float x = bflt(rd32F(M, rec)), y = bflt(rd32F(M, rec + 4u)), z = bflt(rd32F(M, rec + 8u));
        const bool small = rd8F(M, rec + 0x18u) & 1u;
        const float range = small ? farSmall : farBig, size = unitSize * float(rd8F(M, rec + 0x15u));
        const float depth = row(m + 8, x, y, z);
        float across = size; u32 alpha;
        if (small) {                                // shrinks and fades towards its range
            const float f = (depth - range) / fneg_(range), g = f * smallGrow;
            alpha = fctiwz_(double(smallAlpha * f));
            across = size * (g > one ? one : g);
        } else alpha = depth > fadeSpan + range ? 0xFFu : fctiwz_(double((fadeTop * (depth - range)) / fadeSpan));
        alpha &= 0xFFu;
        const float s = byteScale * size, t = across * byteScale;
        const auto part = [&](u32 off, float by) { return by * float(s8(rd8F(M, rec + off))); };
        const float axis[3][3] = {{part(0x0C, s), part(0x0D, s), part(0x0E, s)}, {part(0x0F, t), part(0x10, t), part(0x11, t)}, {part(0x12, s), part(0x13, s), part(0x14, s)}};
        for (u32 r = 0; r < 3; ++r) {
            const float* const v = m + 4 * r;
            for (u32 k = 0; k < 3; ++k) wr32S(M, fp + 0x38u + 16u * r + 4u * k, fbits(v[2] * axis[k][2] + (v[0] * axis[k][0] + v[1] * axis[k][1])));
            wr32S(M, fp + 0x44u + 16u * r, fbits(row(v, x, y, z)));
        }
        const float step = s32(i) < s32(s16(rd16F(M, set + 0x22u))) ? lodNear : lodFar;
        s32 level = s32(fctiwz_(double(depth * (lod / step))));
        const s32 last = s32(rd8F(M, rd32F(M, set + 0x1Cu) + kind * 24u + 0x14u)) - 1;
        if (level < 0) level = 0; else if (level > last) level = last;
        float in = 0.0f, out = 0.0f;                // how far this level is blended away, and the finer one still there
        if (level) { const float edge = float(level) * fneg_(step) - blendSpan; if (depth > edge) in = (depth - edge) / blendSpan; }
        if (level > 0) {
            const float edge = float(level) * fneg_(step) - lodLag;
            if (depth > edge) { out = (depth - edge) / blendSpan; if (out > one) out = one; }
        }
        const bool finer = level > 0 && !(out == 0.0f), first = !(in == 0.0f); // the finer one goes first while both show
        if (first && finer) model(kind, level - 1, record(i), alpha, out);
        model(kind, level, record(i), alpha, one - in);
        if (!first && finer) model(kind, level - 1, record(i), alpha, out);
    }
};
#if defined(RL_NX_PCTEST)
void scatterDump(u32 set, u32 view);
#endif
void scatterDraw(Ctx& c) {
    u8* const M = memBase();
    const u32 sp = c.r[1], lr = c.lr, view = c.r[4];
    Scatter w{M, c, c.r[3], sp - 0x198u, {}, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0};
    wr32S(M, sp + 4u, lr); wr32S(M, w.fp, sp);      // the original's frame: its callees store below it
    c.r[1] = w.fp;
    if (rd16F(M, w.set + 0x26u)) { c.r[4] = view + 0x24u; c.lr = 0x7FCA3E34u; f_7FCA46CC(c); }
    for (u32 i = 0; i < 12; ++i) w.m[i] = bflt(rd32F(M, view + 0x74u + 4u * i));
    w.limitX = bflt(rd32F(M, 0x7FDF8090u)); w.limitY = bflt(rd32F(M, 0x7FDF8094u));
    w.smallAlpha = w.k(rd32F(M, 0x7FDE822Cu) == 6u ? 0xFFFFA550u : 0xFFFFA554u);
    w.unitSize = w.k(0xFFFFA560u); w.farSmall = w.k(0xFFFFA558u); w.farBig = w.k(0xFFFFA55Cu);
    w.smallGrow = w.k(0xFFFFA564u); w.one = w.k(0xFFFFA52Cu); w.byteScale = w.k(0xFFFFA570u);
    w.fadeSpan = w.k(0xFFFFA568u); w.fadeTop = w.k(0xFFFFA56Cu); w.lod = w.k(0xFFFFA574u);
    w.lodNear = w.k(0xFFFFA568u); w.lodFar = w.k(0xFFFFA554u); w.lodLag = w.k(0xFFFFA578u); w.blendSpan = w.k(0xFFFFA530u);
#if defined(RL_NX_PCTEST)
    static u32 calls = 0, tested = 0, drawn = 0;
    scatterDump(w.set, view);
#endif
    s_repeat.begin(); // RL-NX (Stage184)
    for (u32 i = 0; s32(i) < s32(s16(rd16F(M, w.set + 0x20u))); i += 4) {
        const u32 left = u32(s16(rd16F(M, w.set + 0x20u))) - i, n = left < 4 ? left : 4, a = w.record(i);
        u8 four[112];
        const u8* q = n == 4 ? nativeSpan(a, 112u, false) : nullptr;
        if (!q) [[unlikely]] {                      // the end, or two pages that are apart on the host
            memset(four, 0, sizeof four);
            for (u32 k = 0; k < n * 28u; k += 4) st32be(four + k, rd32F(M, a + k));
            q = four;
        }
        u32 seen = w.seen(q, rd32F(M, w.set + 0x1Cu));
#if defined(RL_NX_PCTEST)
        tested += n; drawn += u32(__builtin_popcount(seen));
#endif
        for (; seen; seen &= seen - 1) w.draw(i + u32(__builtin_ctz(seen)));
    }
    s_repeat.end();
    c.r[1] = sp; c.lr = lr;
#if defined(RL_NX_PCTEST)
    if (++calls == 1 || calls % 2000 == 0) logf("yavin", "scattered objects: %u calls, %u tested, %u drawn", calls, tested, drawn); // it ran
#endif
}
#if defined(RL_NX_PCTEST)
// R2_SCATTER_DUMP=<file>: every 40th call's operands, for test_stage183.py to run through both bodies
void scatterDump(u32 set, u32 view) {
    static FILE* const f = [] { const char* e = getenv("R2_SCATTER_DUMP"); return e && *e ? fopen(e, "wb") : nullptr; }();
    static u32 n = 0, kept = 0;
    if (!f || n++ % 40 || kept >= 120) return;
    ++kept;
    const auto put = [&](u32 a, u32 size) { for (u32 i = 0; i < size; ++i) fputc(int(rd8(a + i)), f); };
    put(set, 0x28); put(view + 0x74, 48); put(0x7FDF8090u, 8); put(0x7FDE822Cu, 4); put(kR2 + 0xFFFFA520u, 0x70);
    u32 kinds = 0;
    const u32 count = u32(s16(rd16(set + 0x20)));
    for (u32 i = 0; i < count; ++i) { const u32 k = rd8(rd32(set + 0x18) + 28 * i + 0x16) + 1; if (k > kinds) kinds = k; }
    fputc(int(kinds >> 8), f); fputc(int(kinds & 255), f);
    put(rd32(set + 0x1C), kinds * 24); put(rd32(set + 0x18), count * 28);
    fflush(f);
}
#endif
} // namespace

// RL-NX (Stage183)
void hle_ScatteredObjects183(Ctx& c) {
#if defined(RL_NX_ORACLE)
    oracleProbe(0x7FCA3DC4u, c);
#endif
    if (!on(8) || konst(kR2 - 0x5AE0u) != 0.0f) [[unlikely]] return f_7FCA3DC4_orig(c);
    scatterDraw(c);
}

void hle_ShipTrail181(Ctx& c) {
#if defined(RL_NX_ORACLE)
    oracleProbe(0x7FC7B278u, c);
#endif
    if (s32(c.r[4]) != 2) return;                   // 2 is the draw pass; for any other the original only saves and restores registers
    if (!on(1) || g_oracleIo || !gxNativeFifoReady()) return f_7FC7B278_orig(c);
#if defined(RL_NX_PCTEST)
    if (verifying()) return trailVerify(c);
#endif
    Trail& t = s_trail;
    if (!trailPlan(c.r[3], t)) [[unlikely]] return f_7FC7B278_orig(c);
    const bool draws = trailDraws(t);
    trailStore(t);                                  // before any guest call: the spans hold only until then
    if (draws) trailDraw(c, t);
}

#if defined(RL_NX_PCTEST)
// Ours first, then the original from the same state. A hit writes 24 words at out, the hit byte and the shorter length.
// Few of a flight's segments hit anything, so every eighth is also aimed at one of the placed objects, both ways, and
// everything put back.
static void treeVerify(Ctx& c) {
    static u32 turn = 0, hits = 0, flown = 0;
    u32 in[8]; for (u32 i = 0; i < 8; ++i) in[i] = c.r[3 + i];
    const double f1 = c.f[1], f2 = c.f[2];
    struct State { u32 out[24], len; u8 hit; };
    const auto take = [&] { State s; for (u32 i = 0; i < 24; ++i) s.out[i] = rd32(in[5] + 4 * i); s.len = rd32(in[3]); s.hit = rd8(in[6]); return s; };
    const auto give = [&](const State& s) { for (u32 i = 0; i < 24; ++i) wr32(in[5] + 4 * i, s.out[i]); wr32(in[3], s.len); wr8(in[6], s.hit); };
    const auto args = [&] { for (u32 i = 0; i < 8; ++i) c.r[3 + i] = in[i]; c.f[1] = c.ps1[1] = f1; c.f[2] = c.ps1[2] = f2; };
    const auto same = [](const State& a, const State& b) { return !memcmp(a.out, b.out, sizeof a.out) && a.len == b.len && a.hit == b.hit; };
    const State start = take();
    u32 node = in[7], pick = turn * 2654435761u >> 8;
    for (u32 k = 0; node && rd8(node) && k < 16; ++k) { // down to some leaf
        u32 next = 0;
        for (u32 q = 0; q < 4 && !next; ++q) next = rd32(node + 4 + 4 * ((pick + q) & 3));
        node = next; pick = pick >> 2 | pick << 30;
    }
    if (turn++ % 8 == 0 && node && rd8(node + 1)) {
        const u32 object = rd32(in[0] + 0x18) + rd16(rd32(node + 4) + 2 * (pick % rd8(node + 1))) * 28;
        const float size = bflt(rd32(rd32(in[0] + 0x1C) + rd8(object + 0x16) * 24 + 0x10));
        u32 dir[3]; float d[3], sum = 0;
        for (u32 i = 0; i < 3; ++i) {
            dir[i] = rd32(in[2] + 4 * i);
            d[i] = bflt(rd32(object + 4 * i)) - bflt(rd32(in[1] + 4 * i)) + size * 0.4f * (float((pick >> (4 * i)) & 15) / 7.5f - 1.0f);
            sum += d[i] * d[i];
        }
        const float dist = __builtin_sqrtf(sum);
        for (u32 i = 0; i < 3; ++i) wr32(in[2] + 4 * i, fbits(d[i] / dist));
        State longer = start; longer.len = fbits(dist * 1.5f + 1.0f);
        give(longer);
        if (treeWalk(c)) {
            const State ours = take();
            give(longer); args(); f_7FCA522C_orig(c);
            const State game = take();
            if (game.len != longer.len && (++hits < 3 || hits % 1000 == 0)) logf("yavin", "tree: %u aimed segments with a hit", hits);
            s_vTree.add(same(ours, game));
        }
        give(start); args();
        for (u32 i = 0; i < 3; ++i) wr32(in[2] + 4 * i, dir[i]);
    }
    if (!treeWalk(c)) { ++s_vTree.given; args(); return f_7FCA522C_orig(c); }
    const State ours = take();
    give(start); args(); f_7FCA522C_orig(c);
    const State game = take();
    if (game.len != start.len && (++flown < 3 || flown % 200 == 0)) logf("yavin", "tree: %u flown segments with a hit", flown);
    s_vTree.add(same(ours, game));
}
#endif

void hle_CollisionTree181(Ctx& c) {
#if defined(RL_NX_ORACLE)
    oracleProbe(0x7FCA522Cu, c);
#endif
    if (!on(2)) return f_7FCA522C_orig(c);
#if defined(RL_NX_PCTEST)
    if (verifying()) return treeVerify(c);
#endif
    if (!treeWalk(c)) [[unlikely]] f_7FCA522C_orig(c);
}

void hle_ModelMatrixSend181(Ctx& c) {
#if defined(RL_NX_ORACLE)
    oracleProbe(0x7FD2731Cu, c);
#endif
    const u8* const m = nativeSpan(c.r[3], 48u, false);
    u8* const normal = nativeSpan(c.r[4], 36u, true);
    if (!on(4) || g_oracleIo || !m || !normal || !gxNativeFifoReady()) [[unlikely]] return f_7FD2731C_orig(c);
    Matrix r;
    matrixPlan(m, r, konst(0x800A0000u - 0x5540u));
#if defined(RL_NX_PCTEST)
    if (verifying()) {
        static std::vector<u8> got;
        u32 pending, pos = gxPcTapPos(pending);
        f_7FD2731C_orig(c);
        gxPcTapRead(pos, pending, got);
        bool ok = got.size() == kMtxBytes && !memcmp(got.data(), r.bytes, kMtxBytes);
        for (u32 i = 0; i < 9; ++i) ok &= ld32be(normal + 4 * i) == r.normal[i];
        ok &= fbits(float(c.f[1])) == fbits(r.f1) && fbits(float(c.f[2])) == fbits(r.f2) && fbits(float(c.ps1[2])) == fbits(r.p2);
        return s_vMtx.add(ok);
    }
#endif
    for (u32 i = 0; i < 9; ++i) st32be(normal + 4 * i, r.normal[i]);
    gxNativeFifoAppend(r.bytes, kMtxBytes);
    c.f[1] = double(r.f1); c.ps1[1] = double(r.p1); c.f[2] = double(r.f2); c.ps1[2] = double(r.p2);
}

// 8003218C: vertex descriptor (CP 50, 60), the vertex specs (80031CFC) and the vertex size at +4
void hle_VertexDescriptorSend181(Ctx& c) {
#if defined(RL_NX_ORACLE)
    oracleProbe(0x8003218Cu, c);
#endif
    u8* const gx = nativeSpan(rd32(kGx), 0x4F4u, true);
    if (!on(4) || g_oracleIo || !gx || !gxNativeFifoReady()) [[unlikely]] return f_8003218C_orig(c);
    const u32 lo = ld32be(gx + 0x14), hi = ld32be(gx + 0x18);
    u8 pkt[12] = {8, 0x50}; pkt[6] = 8; pkt[7] = 0x60;
    st32be(pkt + 2, lo); st32be(pkt + 8, hi);
    u32 size = u32(__builtin_popcount(lo & 0x1FFu));
    const auto entry = [](u32 table, u32 i) { return u32(rd8(kR13 - 0x5240u + table + i)); };
    size += entry(0x10, (lo >> 9) & 3u) + entry(0x10, (lo >> 11) & 3u) * (2u * gx[0x41D] + 1u) + entry(0x08, (lo >> 13) & 3u) + entry(0x08, (lo >> 15) & 3u);
    for (u32 i = 0; i < 8; ++i) size += entry(0x0C, (hi >> (2 * i)) & 3u);
#if defined(RL_NX_PCTEST)
    if (verifying()) {
        static std::vector<u8> got;
        u32 pending, pos = gxPcTapPos(pending);
        const u32 old = ld32be(gx + 4); const bool has = (gx[0] | gx[1]) != 0;
        f_8003218C_orig(c);
        gxPcTapRead(pos, pending, got);
        return s_vVcd.add(got.size() >= 12 && !memcmp(got.data(), pkt, 12) && ld32be(gx + 4) == (has ? size : old));
    }
#endif
    gxNativeFifoAppend(pkt, 12);
    const u32 sp = c.r[1], lr = c.lr;
    wr32(sp + 4, lr); wr32(sp - 0x20u, sp);
    c.r[1] = sp - 0x20u; c.lr = 0x800321D4u;
    f_80031CFC(c);
    c.r[1] = sp; c.lr = lr;
    if (gx[0] | gx[1]) st32be(gx + 4, size);
    c.r[3] = rd32(kGx);
}
} // namespace rt
