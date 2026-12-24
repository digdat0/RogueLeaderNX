"""RL-NX Stage 183. Two natives cut out of hle_yavin181.cpp and run beside what they replace:
- the scattered objects (7FCA3DC4) against the game's translated body (build-switch/gen, skipped without it): every colour
  and draw call with its operands and matrix, on random maps and, if given, on calls recorded in flight;
- the trail plan with its kept normals against the plain plan of Stage 181 (itself proven against the game's body).
args: [file recorded with R2_SCATTER_DUMP in the PC test program]"""
from pathlib import Path
import re
import subprocess
import sys
import tempfile
from concurrent.futures import ThreadPoolExecutor

root = Path(__file__).resolve().parents[2]
src = (root / "src/runtime/hle_yavin181.cpp").read_text(encoding="utf-8")
CLANG = "C:/Program Files/LLVM/bin/clang++.exe"


def cut(start, end):
    a = src.index(start)
    return src[a:src.index(end, a)]


common = r"""
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <random>
#include <vector>
#include <arm_neon.h>
using u8 = uint8_t; using s8 = int8_t; using s16 = int16_t; using u16 = uint16_t; using u32 = uint32_t; using s32 = int32_t; using u64 = uint64_t;
inline float bflt(u32 v) { return __builtin_bit_cast(float, v); }
inline u32 fbits(float v) { return __builtin_bit_cast(u32, v); }
inline double bdbl(u64 v) { return __builtin_bit_cast(double, v); }
inline u64 dbits(double v) { return __builtin_bit_cast(u64, v); }
inline double s2d(u32 v) { return double(bflt(v)); }
inline u32 d2s(double v) { return fbits(float(v)); }
inline double rsingle(double v) { return double(float(v)); }
inline float fneg_(float v) { return bflt(fbits(v) ^ 0x80000000u); }
inline double fneg_(double v) { return -v; }
inline float fmaF(float a, float b, float c) { return std::fmaf(a, b, c); }
inline double fma_(double a, double b, double c) { return std::fma(a, b, c); }
inline u32 fctiwz_(double v) { if (v != v || v < -2147483648.0) return 0x80000000u; return v >= 2147483648.0 ? 0x7FFFFFFFu : u32(s32(v)); }
inline double ctiwBits(u32 v) { return bdbl(0xFFF8000000000000ull | v); }
inline u8 crS(s32 a, s32 b, u32 so) { return u8((a < b ? 8 : a > b ? 4 : 2) | so); }
inline u8 crU(u32 a, u32 b, u32 so) { return u8((a < b ? 8 : a > b ? 4 : 2) | so); }
inline u8 fcmpvN(double a, double b) { return a < b ? 8 : a > b ? 4 : a == b ? 2 : 1; }
inline u32 rotl(u32 v, u32 n) { return n ? v << n | v >> (32 - n) : v; }
inline u32 ld32be(const u8* p) { u32 v; memcpy(&v, p, 4); return __builtin_bswap32(v); }
inline void st32be(u8* p, u32 v) { v = __builtin_bswap32(v); memcpy(p, &v, 4); }
static u8 mem[32 << 20];
inline u8* at(u32 a) { return mem + ((a - 0x7F000000u) & 0x1FFFFFFu); }
inline u32 rd8(u32 a) { return *at(a); }
inline u32 rd16(u32 a) { return u32(at(a)[0]) << 8 | at(a)[1]; }
inline u32 rd32(u32 a) { return ld32be(at(a)); }
inline void wr32(u32 a, u32 v) { st32be(at(a), v); }
static u32 splitPage = 0;                               // the end of this page is not followed by the next one on the host
static u8* nativeSpan(u32 a, u32 n, bool) { return splitPage && a >> 12 == splitPage && (a + n - 1) >> 12 != splitPage ? nullptr : at(a); }
static bool nativeOverlap(const void* a, u32 an, const void* b, u32 bn) { return (const u8*)a < (const u8*)b + bn && (const u8*)b < (const u8*)a + an; }
static std::mt19937 rng(183);
static float rnd(float r) { return (float(rng() % 200001) - 100000.0f) * r * 1e-5f; }
constexpr u32 kR2 = 0x8009EA20u, kR13 = 0x8009ADA0u;
static float konst(u32 a) { return bflt(rd32(a)); }
"""

scatter = r"""
struct Ctx { u32 r[32]; double f[32], ps1[32]; u8 cr[8]; u32 lr, ctr; };
#define rd32F(M, a) rd32(a)
#define rd32S(M, a) rd32(a)
#define rd16F(M, a) rd16(a)
#define rd8F(M, a) rd8(a)
#define wr32F(M, a, v) wr32(a, v)
#define wr32S(M, a, v) wr32(a, v)
#define stackPtr(M, a) at(a)
#define icountAdd(...) ((void)0)
#define safepoint(...) ((void)0)
#define traceEnter(...) ((void)0)
static u8* memBase() { return mem; }
static u64 rd64S(u8*, u32 a) { return u64(rd32(a)) << 32 | rd32(a + 4); }
static void wr64S(u8*, u32 a, u64 v) { wr32(a, u32(v >> 32)); wr32(a + 4, u32(v)); }
constexpr bool g_trace = false, g_irqPending = false;
static std::vector<u32> calls;
static u32 draws = 0;
static void clobber(Ctx& c) { for (u32 i : {0, 5, 6, 7, 8, 9, 10, 11, 12}) c.r[i] = 0xDEAD0000u + i; for (u32 i = 0; i < 14; ++i) c.f[i] = c.ps1[i] = -7e7; }
static void f_7FC10958(Ctx& c) { for (u32 v : {1u, c.r[1], c.r[3], c.r[4], c.r[5], c.r[6], c.r[7]}) calls.push_back(v); clobber(c); }
static void f_7FC12164(Ctx& c) { for (u32 v : {2u, c.r[1], c.r[3], c.r[4], c.r[5], c.r[6]}) calls.push_back(v); for (u32 i = 0; i < 12; ++i) calls.push_back(rd32(c.r[4] + 4 * i)); ++draws; clobber(c); }
static void f_7FCA46CC(Ctx& c) { for (u32 v : {3u, c.r[1], c.r[3], c.r[4], c.r[5]}) calls.push_back(v); clobber(c); }
struct { void begin() {} void end() {} bool draw(u32, u32, u32) { return false; } void before(u32) {} void after(u32, u32, u32) {} } s_repeat; // RL-NX (Stage184): see test_stage184.py
static void f_7FC10958_reg(Ctx& c, u32 a, u32 b, u32 d, u32 e, u32 g) { c.r[3] = a; c.r[4] = b; c.r[5] = d; c.r[6] = e; c.r[7] = g; f_7FC10958(c); }
static u32 f_7FC12164_reg(Ctx& c, u32 a, u32 b, u32 d, u32 e) { c.r[3] = a; c.r[4] = b; c.r[5] = d; c.r[6] = e; f_7FC12164(c); return c.r[3]; }
static u32 f_7FCA46CC_reg(Ctx& c, u32 a, u32 b, u32 d) { c.r[3] = a; c.r[4] = b; c.r[5] = d; f_7FCA46CC(c); return c.r[3]; }
@GAME@
@OURS@
constexpr u32 kSet = 0x7F100000u, kView = 0x7F101000u, kKinds = 0x7F102000u, kRecs = 0x7F110000u, kStack = 0x80090000u;
static bool both(const char* what, int n) {
    std::vector<u32> got[2];
    for (int way = 0; way < 2; ++way) {
        Ctx c{}; c.r[1] = kStack; c.r[3] = kSet; c.r[4] = kView; c.r[5] = 77; c.lr = 0x7FCA2EE0u;
        for (u32 i = 14; i < 32; ++i) { c.r[i] = i * 3; c.f[i] = c.ps1[i] = double(i); }
        c.r[1] = kStack; wr32(kStack, 0);
        calls.clear();
        way ? scatterDraw(c) : f_7FCA3DC4_orig(c);
        got[way] = calls;
        bool kept = c.r[1] == kStack && c.lr == 0x7FCA2EE0u;
        for (u32 i = 14; i < 32; ++i) kept &= c.r[i] == i * 3 && c.f[i] == double(i);
        if (!kept) { printf("FAIL %s %d: registers, way %d\n", what, n, way); return false; }
    }
    if (got[0] == got[1]) return true;
    size_t d = 0; while (d < got[0].size() && d < got[1].size() && got[0][d] == got[1][d]) ++d;
    printf("FAIL %s %d: word %zu of %zu and %zu\n", what, n, d, got[0].size(), got[1].size());
    for (size_t i = d > 12 ? d - 12 : 0; i < d + 12 && i < got[0].size() && i < got[1].size(); ++i) printf("%zu: %08X %08X (%g %g)\n", i, got[0][i], got[1][i], bflt(got[0][i]), bflt(got[1][i]));
    return false;
}
static void k(u32 off, float v) { wr32(kR2 + off, fbits(v)); }
int main(int argc, char** argv) {
    const auto pointers = [] { wr32(kSet + 0x18, kRecs); wr32(kSet + 0x1C, kKinds); };
    if (argc > 1) {
        FILE* f = fopen(argv[1], "rb"); if (!f) return 1;
        const auto get = [&](u32 a, u32 n) { return fread(at(a), 1, n, f) == n; };
        int n = 0; u32 records = 0;
        while (get(kSet, 0x28)) {
            if (!get(kView + 0x74, 48) || !get(0x7FDF8090u, 8) || !get(0x7FDE822Cu, 4) || !get(kR2 + 0xFFFFA520u, 0x70)) break;
            const u32 kinds = u32(fgetc(f)) << 8, all = kinds | u32(fgetc(f)), count = rd16(kSet + 0x20);
            if (!get(kKinds, all * 24) || !get(kRecs, count * 28)) break;
            pointers(); records += count;
            if (!both("recorded", n++)) return 1;
        }
        printf("recorded: %d calls, %u objects, %u draws\n", n, records, draws / 2);
        return n && draws ? 0 : 1;
    }
    const u32 seed = argc > 0 ? u32(atoi(getenv("SEED") ? getenv("SEED") : "0")) : 0; rng.seed(183 + seed);
    k(0xFFFFA520u, 0.0f); k(0xFFFFA52Cu, 1.0f); wr32(kR2 + 0xFFFFA548u, 0x43300000u); wr32(kR2 + 0xFFFFA54Cu, 0x80000000u); wr32(kR2 + 0xFFFFA580u, 0x43300000u); wr32(kR2 + 0xFFFFA584u, 0);
    u32 kinds[3] = {};
    for (int n = 0; n < 1500; ++n) {
        k(0xFFFFA530u, 5.0f + std::fabs(rnd(20))); k(0xFFFFA550u, 128.0f); k(0xFFFFA554u, 255.0f + float(rng() % 2) * 90.0f); k(0xFFFFA558u, -60.0f - float(rng() % 90)); k(0xFFFFA55Cu, -300.0f);
        k(0xFFFFA560u, 1.0f / 64.0f); k(0xFFFFA564u, 3.0f); k(0xFFFFA568u, 40.0f + float(rng() % 30)); k(0xFFFFA56Cu, 255.0f); k(0xFFFFA570u, 1.0f / 127.0f); k(0xFFFFA574u, -1.0f); k(0xFFFFA578u, 7.0f);
        wr32(0x7FDF8090u, fbits(0.9f)); wr32(0x7FDF8094u, fbits(0.6f)); wr32(0x7FDE822Cu, rng() % 3 ? 6 : 2);
        for (u32 i = 0; i < 12; ++i) wr32(kView + 0x74 + 4 * i, fbits(i % 4 == 3 ? rnd(40) : rnd(1)));
        for (u32 i = 0; i < 16; ++i) { for (u32 j = 0; j < 4; ++j) wr32(kKinds + 24 * i + 4 * j, 0x81000000u + 16 * i + j); wr32(kKinds + 24 * i + 16, fbits(std::fabs(rnd(9)))); at(kKinds + 24 * i + 20)[0] = u8(1 + rng() % 4); }
        const u32 count = rng() % 90;
        for (u32 i = 0; i < count; ++i) {
            const u32 r = kRecs + 28 * i;
            for (u32 j = 0; j < 28; j += 4) wr32(r + j, rng());
            for (u32 j = 0; j < 3; ++j) wr32(r + 4 * j, fbits(rnd(rng() % 2 ? 300.0f : 60.0f)));
            if (rng() % 400 == 0) wr32(r, 0x7FC00000u);     // not a number
            at(r + 0x16)[0] = u8(rng() % 16); at(r + 0x17)[0] = rng() % 6 ? 1 : 0;
        }
        memset(at(kRecs + 28 * count), 0xFF, 112);          // nothing past the end counts
        pointers(); wr32(kSet + 0x20, count << 16 | (rng() % (count + 1))); wr32(kSet + 0x24, rng() % 2);
        splitPage = rng() % 2 ? kRecs >> 12 : 0;
        const u32 before = draws;
        if (!both("random", n)) return 1;
        ++kinds[draws == before ? 0 : draws - before < 8 ? 1 : 2];
    }
    if (kinds[2] < 300 || draws < 9000) { printf("FAIL the cases are too thin: %u %u %u, %u draws\n", kinds[0], kinds[1], kinds[2], draws); return 1; }
    puts("ok"); return 0;
}
"""

trail = r"""
static void logf(const char*, const char*, ...) {}
@OURS@
// the plan of Stage 181: every normal worked out anew
namespace plain {
V3 along(const V3& p, const V3& n, double w) { return {float(fma_(n.x, w, p.x)), float(fma_(n.y, w, p.y)), float(fma_(n.z, w, p.z))}; }
void put(std::vector<u8>& o, const V3& p, u32 s) { u8 b[14]; st32be(b, fbits(p.x)); st32be(b + 4, fbits(p.y)); st32be(b + 8, fbits(p.z)); b[12] = u8(s >> 8); b[13] = u8(s); o.insert(o.end(), b, b + 14); }
std::vector<u8> plan(u32 self) {
    std::vector<u8> o;
    const u32 count = rd32(self + 0xE8), size = rd32(self + 0xEC), ring = rd32(self + 0xE0);
    if (!count) return o;
    const float lo = konst(kR2 - 0x62E8u), one = konst(kR2 - 0x6304u), dt = konst(kR13 - 0x5028u), half = konst(kR2 - 0x62A0u), full = konst(kR2 - 0x629Cu), limit = konst(kR2 - 0x62A8u);
    const float width = konst(self + 0x11C), grow = konst(self + 0x120) / float(size);
    u32 cursor = rd32(self + 0xE4) - 1u; if (s32(cursor) < 0) cursor = size - 1;
    const u32 bright = count >> 1;
    const auto point = [&](u32 i) { return ring + (cursor + size - i) % size * 28u; };
    const auto vec = [&](u32 a) { return V3{konst(a), konst(a + 4), konst(a + 8)}; };
    const auto faded = [&](u32 i) { return clampF(konst(point(i) + 0x18) - dt, lo, one); };
    const bool fromPoint = rd8(self + 0x114) != 0;
    V3 pos = vec(fromPoint ? point(0) : self + 0xF0), step{}, dir{}, n1{}, n2{};
    float fadePrev = fromPoint ? faded(0) : konst(self + 0x108), wPrev = one, wNext = one, dimPrev = one;
    for (u32 i = fromPoint ? 1 : 0, seg = 0; i < count; ++i, ++seg) {
        const V3 cur = vec(point(i)), heading = vec(point(i) + 12), d{cur.x - pos.x, cur.y - pos.y, cur.z - pos.z};
        const V3 a = seg ? unit(blend(d, step, half)) : d, b = seg ? unit(blend(heading, dir, half)) : heading;
        const V3 c1 = cross(b, a), c2 = cross(a, c1), m1 = unit(c1), m2 = unit(c2);
        if (!seg) { n1 = m1; n2 = m2; }
        float dim = one;
        if (seg > bright) { float k = float(seg - bright) / float(bright); k = (one - k) >= 0.0f ? k : one; dim = one - k; }
        const u32 aPrev = fctiwz_(double((full * dimPrev) * fadePrev)) & 0xFFu, aCur = fctiwz_(double((full * dim) * konst(point(i) + 0x18))) & 0xFFu;
        if (aPrev | aCur) {
            const double w = double(width * wPrev), v = double(width * wNext); const u32 sPrev = aPrev << 3, sCur = aCur << 3;
            o.push_back(0x98); o.push_back(0); o.push_back(10);
            put(o, along(cur, m2, v), sCur); put(o, along(pos, n2, w), sPrev); put(o, along(cur, m1, v), sCur); put(o, along(pos, n1, w), sPrev);
            put(o, along(cur, m2, -v), sCur); put(o, along(pos, n2, -w), sPrev); put(o, along(cur, m1, -v), sCur); put(o, along(pos, n1, -w), sPrev);
            put(o, along(cur, m2, v), sCur); put(o, along(pos, n2, w), sPrev);
        }
        wPrev = wNext; const float g = wNext + grow; wNext = (limit - g) >= 0.0f ? g : limit;
        dimPrev = dim; step = d; dir = heading; n1 = m1; n2 = m2; pos = cur; fadePrev = faded(i);
    }
    return o;
}
}
int main() {
    rng.seed(183 + u32(atoi(getenv("SEED") ? getenv("SEED") : "0")));
    const auto f = [](u32 a, float v) { wr32(a, fbits(v)); };
    f(kR2 - 0x62E8u, 0.0f); f(kR2 - 0x6304u, 1.0f); f(kR13 - 0x5028u, 0.03f); f(kR2 - 0x62A0u, 0.5f); f(kR2 - 0x629Cu, 255.0f); f(kR2 - 0x62A8u, 4.0f);
    // more trails than the memo holds, some rings too large or too small for it, a few of them end and start anew elsewhere
    constexpr u32 kTrails = 300;
    struct Fly { V3 p, d; u32 size; } fly[kTrails];
    const auto self = [](u32 i) { return 0x7F200000u + i * 0x130u; };
    const auto start = [&](u32 i) {
        const u32 a = self(i); static u32 room = 0; room = (room + 1) % 400; // 400 rings of at most 128 points
        Fly& y = fly[i]; y = {{rnd(900), rnd(90), rnd(900)}, {rnd(3), rnd(1), rnd(3)}, rng() % 8 ? 75u : 2u + rng() % 100u};
        for (u32 k = 0; k < 0x124; k += 4) wr32(a + k, 0);
        wr32(a + 0xE0, 0x7F300000u + room * 28 * 128); wr32(a + 0xEC, y.size); f(a + 0x11C, 0.4f); f(a + 0x120, rng() % 2 ? 2.5f : 9.0f); at(a + 0x114)[0] = u8(rng() % 2); // it starts at a point or at the ship
         f(a + 0x108, 1.0f);
    };
    for (u32 i = 0; i < kTrails; ++i) start(i);
    static Trail t; u64 strips = 0; u32 plans = 0;
    for (u32 frame = 0; frame < 700; ++frame) {
        splitPage = 0x7F300u + rng() % 256;
        if (frame == 400) f(kR2 - 0x62A0u, 0.4f);           // the weight changes: nothing kept may be used
        const u32 flying = frame % 200 < 150 ? 40 : kTrails; // few enough for the memo, then too many
        for (u32 i = 0; i < flying; ++i) {
            Fly& y = fly[i]; const u32 a = self(i), ring = rd32(a + 0xE0), size = rd32(a + 0xEC);
            if (rng() % 300 == 0) start(i);
            if (rng() % 5) {                                // a new point, sometimes one that does not move
                if (rng() % 9) { y.d = {y.d.x + rnd(0.3f), y.d.y + rnd(0.3f), y.d.z + rnd(0.3f)}; y.p = {y.p.x + y.d.x, y.p.y + y.d.y, y.p.z + y.d.z}; }
                const u32 k = rd32(a + 0xE4), at_ = ring + k * 28; const float v[7] = {y.p.x, y.p.y, y.p.z, y.d.x, y.d.y, y.d.z, 1.0f};
                for (u32 j = 0; j < 7; ++j) f(at_ + 4 * j, v[j]);
                wr32(a + 0xE4, (k + 1) % size); if (rd32(a + 0xE8) < size) wr32(a + 0xE8, rd32(a + 0xE8) + 1);
            }
            if (rng() % 500 == 0) f(ring + rng() % size * 28 + 4 * (rng() % 6), rnd(50)); // an old point is changed after all
            if (rng() % 60 == 0) f(ring + rng() % size * 28 + 24, 1.0f);                   // or shows again after it has faded
            f(a + 0xF0, y.p.x + 0.1f); f(a + 0xF4, y.p.y); f(a + 0xF8, y.p.z);
            const std::vector<u8> want = plain::plan(a);
            if (!trailPlan(a, t)) { printf("FAIL frame %u trail %u given back\n", frame, i); return 1; }
            if (want.size() != t.strips * kStrip || memcmp(want.data(), t.bytes, want.size())) { printf("FAIL frame %u trail %u\n", frame, i); return 1; }
            for (u32 j = 0; j < t.points; ++j) st32be(t.fadeAt[j], fbits(t.fade[j]));
            strips += t.strips; ++plans;
        }
    }
    printf("ok %u plans, %llu strips, normals %u kept, %u made, %u outside, %u placed\n", plans, (unsigned long long)strips, s_ringKept, s_ringMade, s_ringNone, s_ringNew);
    return s_ringKept > 300000 && s_ringMade > 30000 && s_ringNone > 1000 && s_ringNew > 1000 ? 0 : 1;
}
"""

vecs = cut("struct V3 {", "// Everything the trail draws")
plan = vecs + cut("bool trailPlan(", "void trailStore(")
body = cut("struct Scatter {", "#if defined(RL_NX_PCTEST)\nvoid scatterDump") + "static void scatterDump(u32, u32) {}\n" + cut("void scatterDraw(Ctx& c) {", "#if defined(RL_NX_PCTEST)\n// R2_SCATTER_DUMP")
jobs = {"trail": common + "#define RL_NX_PCTEST 1\n" + trail.replace("@OURS@", plan)}
gen = root / "build-switch/gen"
game = None
if gen.is_dir():
    for p in gen.glob("code_03*.cpp"):
        m = re.search(r"^void f_7FCA3DC4_orig\(Ctx& __restrict c\) \{\n.*?^\}\n", p.read_text(encoding="utf-8"), re.M | re.S)
        game = m[0] if m else game
    assert game, "7FCA3DC4 is not hooked in build-switch/gen"
    jobs["scatter"] = common + scatter.replace("@GAME@", game).replace("@OURS@", body)
else:
    print("no translated code here: the scattered objects are not compared")

with tempfile.TemporaryDirectory() as d:
    def build(name):
        f, exe = Path(d) / f"{name}.cpp", Path(d) / f"{name}.exe"
        f.write_text(jobs[name], encoding="utf-8")
        r = subprocess.run([CLANG, "--target=x86_64-w64-windows-gnu", "--sysroot=C:/msys64/ucrt64", "-fuse-ld=lld", "-static", "-std=c++20", "-O2", "-ffp-contract=off", "-fno-strict-aliasing",
                            "-march=x86-64-v2", "-mavx", "-w", "-I", str(root / "switch/pctest/include"), str(f), "-lpthread", "-o", str(exe)], capture_output=True, text=True)
        assert r.returncode == 0, r.stderr[:4000]
        return exe

    def run(exe, *args, seed=0):
        import os
        r = subprocess.run([str(exe), *args], capture_output=True, text=True, env={**os.environ, "SEED": str(seed)})
        assert r.returncode == 0, f"{exe.stem} seed {seed}: {r.returncode} {r.stdout.strip()}"
        return r.stdout.strip()

    with ThreadPoolExecutor(3) as pool:
        exes = dict(zip(jobs, pool.map(build, jobs)))
        work = [pool.submit(run, e, seed=s) for e in exes.values() for s in range(4)]
        if len(sys.argv) > 1:
            work.append(pool.submit(run, exes["scatter"], sys.argv[1]))
        for w in work:
            print(w.result())

hooks = (root / "config/GSWE64/hooks.txt").read_text(encoding="utf-8")
syms = (root / "config/GSWE64/symbols.txt").read_text(encoding="utf-8")
assert re.search(r"^7FCA3DC4 ScatteredObjects183\b", syms, re.M) and "\nhle ScatteredObjects183\n" in hooks and "\nabi ScatteredObjects183\n" in hooks
assert "f_7FCA3DC4_orig(c)" in cut("void hle_ScatteredObjects183(Ctx& c)", "\n}\n")
print("PASS: Stage 183 trail memo and scattered objects")
