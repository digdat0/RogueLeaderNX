// CPU helpers called by recompiled code: SPRs, cache ops, paired-single quantization,
// estimates, indirect dispatch.
#include <algorithm>
#include <atomic>  // RL-NX (Stage194)
#include <cmath>
#include <cstring>
#include <limits>
#include <vector>

#include "runtime.h"
#ifdef __SWITCH__
#include "../../switch/deko/stage136.h"
#endif
#include "table.h"
#include "hw/gx_fifo.h"
#include "perfmon.h"  // RL-NX: PERF LOG counters (quantized psq, locked cache DMA)
#include <ctime>  // RL-NX (Stage193)
#if defined(__SWITCH__) && !defined(RL_NX_PCTEST)
#include <switch.h>  // RL-NX (Stage193): the time zone
#endif
#include <string>

namespace rt {

#if !defined(__SWITCH__) || defined(RL_NX_TRACE)
bool g_trace = false;
#endif
// RL-NX: Register calls start off until the hardware comparison is complete.
bool g_regCallEnabled = false;
void setRegCall(bool on) {
    __atomic_store_n(&g_regCallEnabled, on, __ATOMIC_RELAXED);
    logf("regcall", "REG CALL %s (integer leaf arguments and r3 host return)", on ? "on" : "off");
}
volatile u32 g_irqPending = 0;

// ---------------------------------------------------------------------------------------
// Function lookup: dense tables over each cluster of code addresses.
// ---------------------------------------------------------------------------------------
namespace {
struct Region {
    u32 base = 0, end = 0;
    std::vector<GuestFn> fns;
};
std::vector<Region> s_regions;
std::vector<std::pair<u32, GuestFn>> s_orig;
}  // namespace
// RL-NX (Stage160): Export flat 2-region O(1) lookup tables so ctx.h inline dispatch() skips bl rt::dispatch.
u32 g_fastBase0 = 0, g_fastLen0 = 0, g_fastBase1 = 0, g_fastLen1 = 0;
const GuestFn* g_fastFns0 = nullptr;
const GuestFn* g_fastFns1 = nullptr;

void tableInit() {
    std::vector<FuncEntry> all(g_funcTable, g_funcTable + g_funcCount);
    std::sort(all.begin(), all.end(), [](auto& a, auto& b) { return a.addr < b.addr; });
    for (size_t i = 0; i < all.size();) {
        size_t j = i + 1;
        while (j < all.size() && all[j].addr - all[j - 1].addr < 0x100000) j++;
        Region r;
        r.base = all[i].addr;
        r.end = all[j - 1].addr + 4;
        r.fns.assign((r.end - r.base) / 4, nullptr);
        for (size_t k = i; k < j; k++) r.fns[(all[k].addr - r.base) / 4] = all[k].fn;
        s_regions.push_back(std::move(r));
        i = j;
    }
    if (s_regions.size() >= 1) {
        g_fastBase0 = s_regions[0].base;
        g_fastLen0 = s_regions[0].end - s_regions[0].base;
        g_fastFns0 = s_regions[0].fns.data();
    }
    if (s_regions.size() >= 2) {
        g_fastBase1 = s_regions[1].base;
        g_fastLen1 = s_regions[1].end - s_regions[1].base;
        g_fastFns1 = s_regions[1].fns.data();
    }
    for (const FuncEntry* e = g_origTable; e->fn; e++) s_orig.push_back({e->addr, e->fn});
}

GuestFn lookupFn(u32 addr) {
    if (addr & 3) [[unlikely]] return nullptr;
    const u32 o0 = addr - g_fastBase0;
    if (o0 < g_fastLen0) [[likely]] return g_fastFns0[o0 >> 2];
    const u32 o1 = addr - g_fastBase1;
    if (o1 < g_fastLen1) [[likely]] return g_fastFns1[o1 >> 2];
    for (size_t i = 2; i < s_regions.size(); ++i)
        if (addr >= s_regions[i].base && addr < s_regions[i].end) return s_regions[i].fns[(addr - s_regions[i].base) >> 2];
    return nullptr;
}

GuestFn lookupOrig(u32 addr) {
    for (auto& [a, f] : s_orig)
        if (a == addr) return f;
    return nullptr;
}

// RL-NX (Stage 1): ctx.h gqr0Check - the generated code treats GQR0 as plain floats; a write that says otherwise
// means a psq op somewhere was compiled wrongly. Logged once (regenerate with R2RECOMP_GQR0=0 if it ever fires).
RT_COLD RT_PRESERVE_MOST void gqr0Bad(u32 v) {
    static bool said = false;
    if (said) return;
    said = true;
    logf("cpu", "GQR0 set to %08X, but the recompiled psq ops assume 0 (plain floats): regenerate with R2RECOMP_GQR0=0", v);
}

// RL-NX (Stage 11): ctx.h soCheck - the generated compares assume XER[SO] = 0 (emit.cpp g_so0). Logged once.
RT_COLD RT_PRESERVE_MOST void soBad(u32 v) {
    static bool said = false;
    if (said) return;
    said = true;
    logf("cpu", "XER set to %08X with SO, but the recompiled compares assume SO = 0: regenerate with R2RECOMP_SO0=0", v);
}

#ifdef __SWITCH__
void hle_GridStrip8x18Hot(Ctx&);
void hle_GridStrip4x10Hot(Ctx&);
void hle_GridStrip2x6Hot(Ctx&);
void hle_GridStrip1x4Hot(Ctx&);
#endif
void dispatchSlow(Ctx& c, u32 addr) { // RL-NX (Stage160): out-of-line fallback for inline ctx.h dispatch()
#if defined(__SWITCH__) && !defined(RL_NX_ORACLE)
    // Only the tile caller. Use the actual guest table target, never infer it from LOD.
    if (c.lr==0x7FCC09E4u && s136::on(s136::Stage138) && !g_trace && !RT_WATCHING()) {
        switch (addr) {
        case 0x7FCC20A4u: return hle_GridStrip8x18Hot(c);
        case 0x7FCC21B4u: return hle_GridStrip4x10Hot(c);
        case 0x7FCC2264u: return hle_GridStrip2x6Hot(c);
        case 0x7FCC22E4u: return hle_GridStrip1x4Hot(c);
        default: s136::note138(s136::GridFallback); break;
        }
    }
#endif
    if (GuestFn f = lookupFn(addr)) [[likely]] {
        f(c);
        return;
    }
    // No recompiled function: code built at runtime (the game's heap modules) or an entry the
    // analysis missed. Interpret it; calls out of it reach recompiled code again.
    if (!isMem1(addr) && !isVm(addr)) {
#if defined(RL_NX_FASTMEM)
        extern void fmVecStatus(bool);
        fmVecStatus(true);  // RL-NX (Stage168): was this register lost across a fault?
#endif
        fatal("indirect call to %08X, outside memory (from %s, lr=%08X)", addr, describeAddr(c.curFn).c_str(), c.lr);
    }
    interpret(c, addr);
}

static u32 s_ring[64];
static volatile u32 s_ringPos;
static std::vector<u32> s_logFns;  // R2_LOGFN=addr,addr,...
static std::vector<u32> s_logFnLr;  // the caller filter of each (0: any)
u32 g_watchLo = 0, g_watchHi = 0;  // RL-NX: ctx.h's inline store test reads the block below (RL_NX_WATCH builds)
u8* g_watchBlock = nullptr;        // RL-NX: host base of the watched block, so any guest alias matches
 u32 g_watchBlockLen = 0;
static u32 s_watchValLo = 0, s_watchValHi = 0;  // R2_WATCH_VALUE: 32-bit stores of such values
static double s_watchValFrom = 0;
static u32 s_watchValMinAddr = 0;
bool g_watch = false;
static u32 s_dcbzLo = 0, s_dcbzHi = 0;  // RL-NX: R2_DCBZ, the range whose dcbz clears are logged

void debugInit() {
    if (const char* v = getenv("R2_LOGFN")) {  // addr[@lr],...: @lr logs only calls returning there
        for (const char* p = v; *p;) {
            s_logFns.push_back(u32(strtoul(p, const_cast<char**>(&p), 16)));
            u32 lr = 0;
            if (*p == '@') lr = u32(strtoul(p + 1, const_cast<char**>(&p), 16));
            s_logFnLr.push_back(lr);
            while (*p == ',' || *p == ' ') p++;
        }
#if !defined(__SWITCH__) || defined(RL_NX_TRACE)
        if (!s_logFns.empty()) g_trace = true;
#endif
    }
    if (const char* v = getenv("R2_DCBZ")) {  // RL-NX: whoever clears the matrix pool clears it with dcbz
        char* end = nullptr;
        s_dcbzLo = u32(strtoul(v, &end, 16));
        const u32 len = end && *end == ',' ? u32(strtoul(end + 1, nullptr, 16)) : 32;
        s_dcbzLo &= ~31u;
        s_dcbzHi = s_dcbzLo + len;
    }
    if (const char* v = getenv("R2_WATCH")) {
        char* end = nullptr;
        const u32 lo = u32(strtoul(v, &end, 16));
        u32 len = 4;
        if (end && *end == ',') len = u32(strtoul(end + 1, nullptr, 16));
        g_watchLo = lo;
        g_watchHi = lo + len;
        // RL-NX: the host block lets the inline test match cached, uncached and VM-mapped writes alike.
        g_watchBlock = physPtr(lo, len);
        g_watchBlockLen = g_watchBlock ? len : 0;
        g_watch = true;
    }
    // R2_WATCH_VALUE=<lo>,<hi>[,<from seconds>[,<lowest address>]] (hex but the seconds): every
    // 32-bit guest store of a value in [lo, hi), e.g. a pointer past the end of memory (who
    // wrote it), and DMA writes carrying such a word; the first 20 with the guest call chain
    if (const char* v = getenv("R2_WATCH_VALUE")) {
        char* end = nullptr;
        s_watchValLo = u32(strtoul(v, &end, 16));
        s_watchValHi = end && *end == ',' ? u32(strtoul(end + 1, &end, 16)) : s_watchValLo + 1;
        if (end && *end == ',') s_watchValFrom = strtod(end + 1, &end);
        if (end && *end == ',') s_watchValMinAddr = u32(strtoul(end + 1, nullptr, 16));
        g_watch = true;
        // RL-NX: a by-value watch has no block; let every store through to watchStore instead.
        g_watchBlock = physPtr(0, 4);
        g_watchBlockLen = g_watchBlock ? kGuestRamSize : 0;
    }
}

// R2_WATCH_PTR (main.cpp): the watched range follows a pointer the game keeps
void watchSet(u32 lo, u32 len) {
    g_watchLo = lo;
    g_watchHi = lo + len;
    g_watchBlock = len ? physPtr(lo, len) : nullptr;  // RL-NX: the inline test's host block
    g_watchBlockLen = g_watchBlock ? len : 0;
    g_watch = len != 0;
}

void watchStore(u32 a, u32 v, int size) {
    if (size == 4 && v >= s_watchValLo && v < s_watchValHi && a < 0xCC000000 && a >= s_watchValMinAddr) {
        static int n = 0;
        static const u64 t0 = tbNow();
        if (n < 200 && double(tbNow() - t0) / double(kTbClock) >= s_watchValFrom) {
            const Ctx& c = curCtx();
            logf("watch", "value store %08X = %08X in %s (lr %08X)%s%s", a, v, describeAddr(c.curFn).c_str(), c.lr,
                 n < 20 ? " " : "", n < 20 ? guestBacktrace().c_str() : "");
            n++;
        }
    }
    // RL-NX: an RL_NX_WATCH build has already tested the block by host pointer in ctx.h (that is what makes
    // an uncached or VM-mapped write visible), so the guest-address range must not reject it again.
#if !defined(RL_NX_WATCH)
    if (a + u32(size) <= g_watchLo || a >= g_watchHi) return;
#endif
    const Ctx& c = curCtx();
    logf("watch", "store%d %08X = %08X in %s (lr %08X)", size * 8, a, v, describeAddr(c.curFn).c_str(), c.lr);
    // R2_WATCH_BT=<n>: the guest call chain with the first n stores (who got there)
    static int bt = getenv("R2_WATCH_BT") ? atoi(getenv("R2_WATCH_BT")) : 0;
    if (bt > 0) {
        bt--;
        logf("watch", "  r1 %08X %s", c.r[1], guestBacktrace().c_str());
    }
}

// Host-side writes into guest memory (DMA, HLE): same R2_WATCH range, physical addresses.
void watchHost(u32 phys, u32 len, const char* who) {
    if (!g_watch) return;
    if (s_watchValHi > s_watchValLo) {  // R2_WATCH_VALUE: words of the DMA'd data
        const u8* d = physPtr(phys & 0x1FFFFFFC, len);
        static int n = 0;
        for (u32 i = 0; d && i + 4 <= len && n < 50; i += 4) {
            const u32 w = u32(d[i] << 24 | d[i + 1] << 16 | d[i + 2] << 8 | d[i + 3]);
            if (w >= s_watchValLo && w < s_watchValHi && (0x80000000u | ((phys & 0x1FFFFFFC) + i)) >= s_watchValMinAddr) {
                logf("watch", "%s wrote %08X at %08X (in %s)", who, w, (phys & 0x1FFFFFFC) + i,
                     describeAddr(curCtx().curFn).c_str());
                n++;
            }
        }
    }
    if (g_watchHi <= g_watchLo) return;
    const u32 lo = g_watchLo & 0x1FFFFFFF, hi = lo + (g_watchHi - g_watchLo);
    phys &= 0x1FFFFFFF;
    if (phys + len <= lo || phys >= hi) return;
    const u8* p = physPtr(lo, 4);
    logf("watch", "%s writes %08X+%X; watched word now %08X (in %s)", who, phys, len,
         p ? u32(p[0] << 24 | p[1] << 16 | p[2] << 8 | p[3]) : 0, describeAddr(curCtx().curFn).c_str());
}

RT_COLD RT_PRESERVE_MOST void traceEnter(Ctx& c, u32 addr) {
    c.curFn = addr;
    s_ring[s_ringPos & 63] = addr;
    s_ringPos = s_ringPos + 1;
    if (!s_logFns.empty()) [[unlikely]] {
        for (size_t i = 0; i < s_logFns.size(); i++)
            if (s_logFns[i] == addr && (!s_logFnLr[i] || s_logFnLr[i] == c.lr)) {
                logf("call", "%s(r3=%08X r4=%08X r5=%08X r6=%08X r7=%08X f1=%g f2=%g f3=%g) lr=%08X r1=%08X r2=%08X r13=%08X",
                     describeAddr(addr).c_str(), c.r[3], c.r[4], c.r[5], c.r[6], c.r[7], c.f[1], c.f[2], c.f[3], c.lr, c.r[1],
                     c.r[2], c.r[13]);
                break;
            }
    }
}
void printTraceRing(FILE* f, int n) {
    const u32 pos = s_ringPos;
    for (int i = n; i >= 1; i--) {
        const u32 a = s_ring[(pos - u32(i)) & 63];
        if (!a) continue;
        const char* nm = symName(a);
        fprintf(f, "  %08X %s\n", a, nm ? nm : "");
    }
}
std::string traceRing(int n) {
    std::string out;
    const u32 pos = s_ringPos;
    for (int i = n; i >= 1; i--) {
        const u32 a = s_ring[(pos - u32(i)) & 63];
        if (!a) continue;
        out += describeAddr(a);
        out += i > 1 ? " > " : "";
    }
    return out;
}

// ---------------------------------------------------------------------------------------
// Special purpose registers
// ---------------------------------------------------------------------------------------
namespace {
u32 s_spr[1024];
u64 s_tbOffset = 0;  // guest TB = host TB + offset (TBL/TBU writes)

void lockedCacheDma() {
    const u32 u = s_spr[922], l = s_spr[923];
    u32 lines = ((u & 0x1F) << 2) | ((l >> 2) & 3);
    if (!lines) lines = 128;
    const u32 mem = u & ~0x1Fu;
    const u32 lc = l & ~0x1Fu;
    const bool load = (l >> 4) & 1;
    const u32 bytes = lines * 32;
    RlPmScope pmTimer(RLPM_LC_DMA);  // RL-NX: PERF LOG - time and bytes of locked cache DMA
    rl_pm.lcDmaBytes += bytes;
    // MEM_ADDR is physical; LC_ADDR is the locked cache's effective address (0xE00xxxxx).
    u8* lcp = hp(kLockedCache + (lc & (kLockedCacheSize - 1)));  // RL-NX: hp covers the Switch locked cache
    if ((lc & (kLockedCacheSize - 1)) + bytes > kLockedCacheSize) fatal("locked cache DMA past the cache: lc=%08X len=%u", lc, bytes);
    u8* mp = physPtr(mem, bytes);
    if (!mp) fatal("locked cache DMA to unmapped memory %08X (len %u)", mem, bytes);
    if (load) memcpy(lcp, mp, bytes);
    else {
        memcpy(mp, lcp, bytes);
        // RL-NX: this memcpy is how the 12-slot matrix pool (00D982A0+780) is written - the SDK builds XF array
        // data in the locked cache and DMAs it out - so neither a guest store nor dcbz is ever seen there and
        // R2_WATCH could not name it. Report the DMA instead.
        watchHost(mem, bytes, "locked cache DMA");
    }
    s_spr[923] &= ~3u;  // T and F clear: done
}
}  // namespace

u32 mfspr(Ctx& c, u32 spr) {
    switch (spr) {
    case 18: return c.dsisr;
    case 19: return c.dar;
    case 22: return decRead();
    case 26: return c.srr0;
    case 27: return c.srr1;
    case 272: case 273: case 274: case 275: return c.sprg[spr - 272];
    case 268: return u32(tbNow() + s_tbOffset);
    case 269: return u32((tbNow() + s_tbOffset) >> 32);
    case 287: return 0x00083214;  // PVR: Gekko
    case 920: return s_spr[920] & ~0x0F000000u;  // HID2: DMA queue length 0
    case 921: return s_spr[921] & ~1u;           // WPAR: buffer empty
    default: return s_spr[spr & 1023];
    }
}

void mtspr(Ctx& c, u32 spr, u32 v) {
    switch (spr) {
    case 18: c.dsisr = v; return;
    case 19: c.dar = v; return;
    case 22: decWrite(v); return;
    case 26: c.srr0 = v; return;
    case 27: c.srr1 = v; return;
    case 272: case 273: case 274: case 275: c.sprg[spr - 272] = v; return;
    case 284: s_tbOffset = (s_tbOffset & ~0xFFFFFFFFull) + v - u32(tbNow()); return;  // TBL write (approximate)
    case 285: return;                                                                // TBU write
    case 25:
        s_spr[25] = v;
        vmSetSdr1(v);
        return;
    case 921:
        s_spr[921] = v;
        gxResetGatherPipe();
        return;
    case 923:
        s_spr[923] = v;
        if (v & 2) lockedCacheDma();
        return;
    default: s_spr[spr & 1023] = v; return;
    }
}

// RL-NX (Stage193): the console's clock (upstream Red Two issue 49: Tatooine and Imperial Academy Heist always at night).
// On the GameCube the IPL sets the time base to the RTC's local time before the game starts, and the game reads the time of
// day from it (OSGetTime). Ours counted from 0 at every start: 2000-01-01 00:00, midnight. It now starts at the console's
// local time. R2_CLOCK=<hh>[:<mm>] (tests): today at that time.
namespace {
constexpr s64 kEpoch2000 = 946684800;  // 2000-01-01 00:00 UTC in Unix seconds
s64 s_localBias = 0;                   // local wall clock minus UTC, seconds (+ R2_CLOCK's shift)

s64 secondsOf(s64 y, int mon, int day, int h, int m, int s) {  // since 1970, of a wall clock read as UTC (mon 1..12)
    y -= mon <= 2;
    const s64 era = y / 400, yoe = y - era * 400;
    const s64 doy = (153 * (mon + (mon > 2 ? -3 : 9)) + 2) / 5 + day - 1;
    return (era * 146097 + yoe * 365 + yoe / 4 - yoe / 100 + doy - 719468) * 86400 + h * 3600 + m * 60 + s;
}
}  // namespace

void clockInit() {
    if (envFlag("R2_DETERMINISTIC")) return;  // those runs need the same clock every time
    const time_t now = time(nullptr);
    int y, mon, day, h, m, s;
    const char* from = "local time";
#if defined(__SWITCH__) && !defined(RL_NX_PCTEST)
    TimeCalendarTime ct{};
    TimeCalendarAdditionalInfo info{};
    if (R_SUCCEEDED(timeToCalendarTimeWithMyRule(u64(now), &ct, &info))) {
        y = ct.year; mon = ct.month; day = ct.day; h = ct.hour; m = ct.minute; s = ct.second;
    } else
#endif
    {
        tm lt{};
#ifdef _WIN32
        localtime_s(&lt, &now);
#else
        localtime_r(&now, &lt);
#endif
        y = lt.tm_year + 1900; mon = lt.tm_mon + 1; day = lt.tm_mday; h = lt.tm_hour; m = lt.tm_min; s = lt.tm_sec;
#if defined(__SWITCH__) && !defined(RL_NX_PCTEST)
        from = "the time zone could not be read";
#endif
    }
    if (const char* c = getenv("R2_CLOCK"); c && *c) {
        int th = 0, tm = 0;
        if (sscanf(c, "%d:%d", &th, &tm) >= 1) { h = th; m = tm; s = 0; from = "R2_CLOCK"; }
    }
    const s64 wall = secondsOf(y, mon, day, h, m, s);
    if (wall < kEpoch2000) {  // a clock that was never set
        logf("clock", "the console's clock is before 2000: the game keeps 2000-01-01 00:00");
        return;
    }
    s_localBias = wall - s64(now);
    s_tbOffset = u64(wall - kEpoch2000) * kTbClock - tbNow();
    logf("clock", "the console's clock: %04d-%02d-%02d %02d:%02d (%s)", y, mon, day, h, m, from);
}

u32 rtcSeconds() { return u32(s64(time(nullptr)) + s_localBias - kEpoch2000); }  // RL-NX (Stage193): local, as on the console

// RL-NX (Stage194): Debug tab, MISSION TIME. The game looks at the hour in one place, when a mission starts
// (BriefingFirstPart 7FD8057C: Tatooine 6/10/16/20 h, Academy 6/18 h), through OSGetTime called with this return address.
// Only that call gets another hour (half past, far from any edge); the running clock and its timers never move.
constexpr u32 kMissionTimeLr = 0x7FD805A0u;
static std::atomic<int> s_forcedHour{-1};
void clockForceHour(int hour) { s_forcedHour.store(hour >= 0 && hour < 24 ? hour : -1, std::memory_order_relaxed); }
int clockForcedHour() { return s_forcedHour.load(std::memory_order_relaxed); }
static u64 missionTime(u64 t) {
    const int hour = clockForcedHour();
    const u64 day = u64(86400) * kTbClock;
    if (hour >= 0) t = t / day * day + u64(hour * 3600 + 1800) * kTbClock;
    static int s_last = -2;  // guest thread only
    const int now = int(t % day / (u64(3600) * kTbClock));
    if (now != s_last) logf("clock", "mission time: %02d h (%s)", s_last = now, hour >= 0 ? "MISSION TIME row" : "the console's clock");
    return t;
}

u32 mftb(Ctx& c, u32 which) {
    u64 t = g_oracleIo ? g_oracleTb : tbNow() + s_tbOffset;  // RL-NX (9.55): frozen inside an oracle probe
    if (c.lr == kMissionTimeLr && !g_oracleIo) [[unlikely]] t = missionTime(t);  // RL-NX (Stage194)
    return which == 269 ? u32(t >> 32) : u32(t);
}

extern volatile u32 g_irqLine;
void mtmsr(Ctx& c, u32 v, u32 pc) {
    c.msr = v;
    if ((v & 0x8000) && (g_irqPending || g_irqLine)) safepoint(c, pc);
}

// RL-NX: R2_DCBZ=<phys>,<len>: a dcbz whose 32-byte block overlaps that range is logged with the guest call
// chain. The 12-slot matrix pool (00D982A0+780) is cleared at frame 226 by dcbz, which memsets the host bytes
// directly and never reaches watchStore, so R2_WATCH cannot see the clear or anything that follows it.
void dcbz(Ctx& c, u32 a) {
    a &= ~31u;
    if (isIo(a)) return;
    if (s_dcbzHi && a + 32u > s_dcbzLo && a < s_dcbzHi) {
        static int n = 0;
        if (n++ < 12) {
            logf("gfx", "dcbz %08X (%08X..%08X) in %s (lr %08X)", a, s_dcbzLo, s_dcbzHi,
                 describeAddr(c.curFn).c_str(), c.lr);
            if (const int bt = getenv("R2_DCBZ_BT") ? atoi(getenv("R2_DCBZ_BT")) : 0; bt > 0)
                logf("gfx", "  r1 %08X %s", c.r[1], guestBacktrace().c_str());
        }
    }
    memset(hpw(a), 0, 32);
}
void dcbzl(Ctx&, u32 a) {
    a &= ~31u;
    memset(hp(kLockedCache + (a & (kLockedCacheSize - 1))), 0, 32);  // RL-NX: hp covers the Switch locked cache
}
void dcbi(Ctx&, u32) {}
void icbi(Ctx&, u32) {}

// System call (PPCSync): nothing to do. Draining a partly filled gather buffer here was tried
// for the post-menu stall and did not help; the SDK pads with NOPs (GXFlush) before syncing.
void sc(Ctx&, u32) {}

void trap(Ctx& c, u32 pc) { logf("cpu", "trap at %08X (lr=%08X)", pc, c.lr); }

RT_COLD void illegal(Ctx& c, u32 pc, u32 word) {
    fatal("illegal instruction %08X at %08X (fn %s)", word, pc, describeAddr(c.curFn).c_str());
}

void rfi(Ctx& c, u32 pc) {
    fatal("rfi at %08X outside the HLE'd context switch (srr0=%08X)", pc, c.srr0);
}

void lswi(Ctx& c, u32 rd, u32 ea, u32 n) {
    u32 r = rd - 1, sh = 0;
    for (u32 i = 0; i < n; i++) {
        if (sh == 0) {
            r = (r + 1) & 31;
            c.r[r] = 0;
            sh = 32;
        }
        sh -= 8;
        c.r[r] |= rd8(ea + i) << sh;
    }
}
void stswi(Ctx& c, u32 rs, u32 ea, u32 n) {
    u32 r = rs - 1, sh = 0;
    for (u32 i = 0; i < n; i++) {
        if (sh == 0) {
            r = (r + 1) & 31;
            sh = 32;
        }
        sh -= 8;
        wr8(ea + i, (c.r[r] >> sh) & 0xFF);
    }
}

// ---------------------------------------------------------------------------------------
// Floating point
// ---------------------------------------------------------------------------------------
double fres(double v) { return double(float(1.0 / v)); }
double frsqrte(double v) { return 1.0 / std::sqrt(v); }

u32 fctiw(Ctx& c, double v, bool truncate) {
    if (v != v) return 0x80000000u;
    double r;
    if (truncate) r = std::trunc(v);
    else {
        switch (c.fpscr & 3) {
        case 0: r = std::nearbyint(v); break;  // host default: round to nearest even
        case 1: r = std::trunc(v); break;
        case 2: r = std::ceil(v); break;
        default: r = std::floor(v); break;
        }
    }
    if (r >= 2147483648.0) return 0x7FFFFFFFu;
    if (r < -2147483648.0) return 0x80000000u;
    return u32(s32(r));
}

static inline s32 sext6(u32 v) { return (v & 0x20) ? s32(v | ~0x3Fu) : s32(v); }

// GQR scale fields (6-bit signed exponents) -> 2^-e for loads, 2^e for stores. A table: ldexp
// was a hot spot (psq_l runs for most float loads in the game's vector code).
struct QuantScales {
    float load[64], store[64];
    QuantScales() {
        for (u32 i = 0; i < 64; i++) {
            load[i] = std::ldexp(1.0f, -sext6(i));
            store[i] = std::ldexp(1.0f, sext6(i));
        }
    }
};
static const QuantScales s_quant;
// RL-NX (Stage105): exported for inline quantized psqLdF/psqStF in ctx.h.
const float* const g_psqLoadScale RT_HIDDEN = s_quant.load;
const float* const g_psqStoreScale RT_HIDDEN = s_quant.store;

void psqLoadQ(Ctx& c, u32 fd, u32 a, bool w, u32 gqr) {
    rl_pm.psqLdQ++;  // RL-NX: PERF LOG - quantized loads leave the inline float path
    const u32 type = (gqr >> 16) & 7;
    double p0, p1 = 1.0;
    const float scale = s_quant.load[(gqr >> 24) & 0x3F];
    switch (type) {
    case 4:
        p0 = float(rd8(a)) * scale;
        if (!w) p1 = float(rd8(a + 1)) * scale;
        break;
    case 5:
        p0 = float(rd16(a)) * scale;
        if (!w) p1 = float(rd16(a + 2)) * scale;
        break;
    case 6:
        p0 = float(s8(rd8(a))) * scale;
        if (!w) p1 = float(s8(rd8(a + 1))) * scale;
        break;
    case 7:
        p0 = float(s16(rd16(a))) * scale;
        if (!w) p1 = float(s16(rd16(a + 2))) * scale;
        break;
    default:
        p0 = s2d(rd32(a));
        if (!w) p1 = s2d(rd32(a + 4));
        break;
    }
    c.f[fd] = p0;
    c.ps1[fd] = p1;
}

template <typename T>
static T quantize(double v, float scale) {
    float f = float(v) * scale;
    const float lo = float(std::numeric_limits<T>::min()), hi = float(std::numeric_limits<T>::max());
    if (!(f >= lo)) f = lo;  // also NaN
    if (f > hi) f = hi;
    return T(f);
}

void psqStoreQ(Ctx& c, u32 fs, u32 a, bool w, u32 gqr) {
    rl_pm.psqStQ++;  // RL-NX: PERF LOG - quantized stores leave the inline float path
    const u32 type = gqr & 7;
    const float scale = s_quant.store[(gqr >> 8) & 0x3F];
    const double p0 = c.f[fs], p1 = c.ps1[fs];
    switch (type) {
    case 4:
        wr8(a, quantize<u8>(p0, scale));
        if (!w) wr8(a + 1, quantize<u8>(p1, scale));
        break;
    case 5:
        wr16(a, quantize<u16>(p0, scale));
        if (!w) wr16(a + 2, quantize<u16>(p1, scale));
        break;
    case 6:
        wr8(a, u8(quantize<s8>(p0, scale)));
        if (!w) wr8(a + 1, u8(quantize<s8>(p1, scale)));
        break;
    case 7:
        wr16(a, u16(quantize<s16>(p0, scale)));
        if (!w) wr16(a + 2, u16(quantize<s16>(p1, scale)));
        break;
    default:
        wr32(a, d2s(p0));
        if (!w) wr32(a + 4, d2s(p1));
        break;
    }
}

// RL-NX (9.55, locals v2): the quantized paths for psqLd/psqSt (ctx.h), whose FPRs are function locals. They go
// through the existing code with FPR 0 as the carrier and put FPR 0 back, so the two paths cannot drift apart.
// Cold: the PERF LOG counts these (psq_ld_q / psq_st_q) at a few hundred a frame.
// RL-NX (9.57): the direct path. The movie decoder behind the intro and the level-select screen (f_80057970) moves
// its pixels through quantized psq_st into the locked cache, and each one went psqStoreQv -> psqStoreQ -> wrSlow
// once per element (00:56 menu profile: ~15 ms of a 67 ms frame in those three plus psqLoadQ/Qv). For an access
// that lies inside one arena view, the locked cache or one VM page, the host pointer is found once and the pair is
// converted and stored right there, with the same conversions as psqLoadQ/psqStoreQ (quantize, s_quant, s2d/d2s);
// anything else (IO, a page split, a watched address) takes the old path below.
namespace {
inline u8* psqHostPtr(u32 a, u32 n, bool write) {
#if defined(__SWITCH__)
    if (isVm(a)) {
        if (!crossesPage(a, n)) {
            u8* p = (write ? g_vmWrite : g_vmRead)[(a - kVmStart) >> 12];
            if (p) [[likely]] return p + (a & 0xFFFu);
            return write ? vmw(a) : vmr(a);
        }
        return nullptr;
    }
    if (inArenaN(a, n)) return arenaPtr(a);
#endif
    if (a - kLockedCacheBase < kLockedCacheLen && (a & (kLockedCacheLen - 1)) + n <= kLockedCacheLen)
        return lockedCachePtr() + (a & (kLockedCacheLen - 1));
    if (isVm(a) && !crossesPage(a, n)) return write ? vmw(a) : vmr(a);
    return nullptr;
}
// RL-NX (Stage103): single-precision quantize avoiding double conversion on hot float-FPR stores.
template <typename T>
inline T quantizeF(float v, float scale) {
    float f = v * scale;
    const float lo = float(std::numeric_limits<T>::min()), hi = float(std::numeric_limits<T>::max());
    if (!(f >= lo)) f = lo;
    if (f > hi) f = hi;
    return T(f);
}
inline u32 psqBytes(u32 type, bool w) {
    const u32 one = type == 4 || type == 6 ? 1 : type == 5 || type == 7 ? 2 : 4;
    return w ? one : one * 2;
}
inline u16 ldBe16(const u8* p) {
    u16 v;
    memcpy(&v, p, 2);
    return __builtin_bswap16(v);
}
inline void stBe16(u8* p, u16 v) {
    const u16 be = __builtin_bswap16(v);
    memcpy(p, &be, 2);
}
}  // namespace

// RL-NX: QPS LOOP is sampled once at function entry, and GQR guards survive guest safepoints.
namespace { bool s_psqLoop = false; }
void setPsqLoop(bool on) { s_psqLoop=on; logf("qps-loop","QPS LOOP %s (R2_QPS_LOOP / - menu QPS LOOP)",on?"on":"off"); }
bool psqLoopOn() { return s_psqLoop; }
bool psqLoopEnter(const Ctx& c) {
    if(!s_psqLoop || RT_WATCHING())return false;
    const bool formats=c.gqr[5]==0x00040004u && c.gqr[6]==0x10050707u && c.gqr[7]==0x00060006u;
    if(!g_oracleIo) {static u64 calls=0; ++calls;
        if(calls<=2 || !(calls&(calls-1)))logf("qps-loop","7FCC3494 calls=%llu formats=%s gqr5=%08X gqr6=%08X gqr7=%08X",
            (unsigned long long)calls,formats?"specialized":"fallback",c.gqr[5],c.gqr[6],c.gqr[7]);}
    return formats;
}

// RL-NX: Stage 39 caller 7FCC02C0 installs all seven formats. New loops keep independent default-off controls.
namespace {
bool s_psq37=false,s_psq33=false;
bool quantizedLoopEntry39(const Ctx& c,u32 entry,bool enabled,u64& calls) {
    if(!enabled||RT_WATCHING())return false;
    constexpr u32 formats[8]={0,0x08070804u,0x07070807u,0x01040104u,0x01060106u,0x00040004u,0x10050707u,0x00060006u};
    bool match=true;
    for(unsigned i=entry==0x7fcc33c4u?6u:1u;i<8;++i)match&=c.gqr[i]==formats[i]; // RL-NX: 33C4 consumes only GQR6/7.
    if(!g_oracleIo) {
        ++calls;
        if(calls<=2||!(calls&(calls-1)))logf("qps-loop","%08X calls=%llu formats=%s",entry,(unsigned long long)calls,match?"specialized":"fallback");
    }
    return match;
}
}
void setPsq37(bool on){s_psq37=on;logf("qps-loop","QPS 37DC %s (R2_QPS_37DC; next function entry)",on?"on":"off");}
void setPsq33(bool on){s_psq33=on;logf("qps-loop","QPS 33C4 %s (R2_QPS_33C4; next function entry)",on?"on":"off");}
bool psq37On(){return s_psq37;}bool psq33On(){return s_psq33;}
bool psqLoop37Enter(const Ctx& c){static u64 calls=0;return quantizedLoopEntry39(c,0x7fcc37dcu,s_psq37,calls);}
bool psqLoop33Enter(const Ctx& c){static u64 calls=0;return quantizedLoopEntry39(c,0x7fcc33c4u,s_psq33,calls);}

void psqLoadQv(Ctx& c, u32 a, bool w, u32 gqr, double out[2]) {
    {  // RL-NX (9.57): the direct path (see above)
        const u32 type = (gqr >> 16) & 7;
        if (u8* p = psqHostPtr(a, psqBytes(type, w), false)) {
            rl_pm.psqLdQ++;
            const float scale = s_quant.load[(gqr >> 24) & 0x3F];
            double p0, p1 = 1.0;
            switch (type) {
            case 4: p0 = float(p[0]) * scale; if (!w) p1 = float(p[1]) * scale; break;
            case 5: p0 = float(ldBe16(p)) * scale; if (!w) p1 = float(ldBe16(p + 2)) * scale; break;
            case 6: p0 = float(s8(p[0])) * scale; if (!w) p1 = float(s8(p[1])) * scale; break;
            case 7: p0 = float(s16(ldBe16(p))) * scale; if (!w) p1 = float(s16(ldBe16(p + 2))) * scale; break;
            default: p0 = s2d(ld32be(p)); if (!w) p1 = s2d(ld32be(p + 4)); break;
            }
            out[0] = p0;
            out[1] = p1;
            return;
        }
    }
    const double s0 = c.f[0], s1 = c.ps1[0];
    psqLoadQ(c, 0, a, w, gqr);
    out[0] = c.f[0];
    out[1] = c.ps1[0];
    c.f[0] = s0;
    c.ps1[0] = s1;
}
void psqStoreQv(Ctx& c, u32 a, bool w, u32 gqr, double p0, double p1) {
    {  // RL-NX (9.57): the direct path (see psqLoadQv)
        const u32 type = gqr & 7, n = psqBytes(type, w);
        // RL-NX (Stage 4): a quantized pair into the gather pipe (the explosions' particle vertices, ~180,000 a
        // frame at 13:28) is converted straight into the gather buffer, as the elements' wr8/wr16 would put them.
        // RL-NX (Stage 16): tested first - 0xCC008000 is never arena, locked cache or VM, and the pipe is ~63k of
        // these a frame in explosions (1221 log), which went through the three failing host-pointer tests each
        u8* const gp = g_gpCur;
        const bool pipe = (a & 0xFFFFFFF8u) == 0xCC008000u && gp < g_gpLimitP;
        u8* p = pipe ? gp : RT_WATCH_HIT(a, n) ? nullptr : psqHostPtr(a, n, true);
        if (p) {
            rl_pm.psqStQ++;
            const float scale = s_quant.store[(gqr >> 8) & 0x3F];
            switch (type) {
            case 4: p[0] = quantize<u8>(p0, scale); if (!w) p[1] = quantize<u8>(p1, scale); break;
            case 5: stBe16(p, quantize<u16>(p0, scale)); if (!w) stBe16(p + 2, quantize<u16>(p1, scale)); break;
            case 6: p[0] = u8(quantize<s8>(p0, scale)); if (!w) p[1] = u8(quantize<s8>(p1, scale)); break;
            case 7: stBe16(p, u16(quantize<s16>(p0, scale))); if (!w) stBe16(p + 2, u16(quantize<s16>(p1, scale))); break;
            default: st32be(p, d2s(p0)); if (!w) st32be(p + 4, d2s(p1)); break;
            }
            if (pipe) {  // RL-NX (Stage 4): n <= 8 from below 32: inside the 64-byte buffer
                g_gpCur = gp + n;
                if (gp + n >= g_gpLimitP) gxGatherBurst();
            }
            return;
        }
    }
    const double s0 = c.f[0], s1 = c.ps1[0];
    c.f[0] = p0;
    c.ps1[0] = p1;
    psqStoreQ(c, 0, a, w, gqr);
    c.f[0] = s0;
    c.ps1[0] = s1;
}

// RL-NX (Stage107/108/109): Compact preserve_most out-of-line VM/LC/slow helpers + dedicated VM-only fast helpers.
#if defined(__SWITCH__)
static inline u8* nonArenaPtr(u32 a, u32 n, bool write) noexcept {
    if (write && RT_WATCH_HIT(a, n)) return nullptr;
    const u32 o = a - kVmStart;
    if (o < kVmLen) {
        u8* p = (write ? g_vmWrite : g_vmRead)[o >> 12];
        if (p && (a & 0xFFFu) <= 0x1000u - n) [[likely]] return p + (a & 0xFFFu);
    } else if (a - 0xE0000000u <= 0x4000u - n) {
        return g_lockedCache + (a & 0x3FFFu);
    }
    return nullptr;
}
RT_PRESERVE_MOST u8* psqLoopNonArena(u32 a, u32 n, bool write) { return nonArenaPtr(a, n, write); }
RT_PRESERVE_MOST u32 rd8NonArena(u32 a) {
    if (u8* p = nonArenaPtr(a, 1, false)) [[likely]] return *p;
    return rdSlow(a, 1);
}
RT_PRESERVE_MOST u32 rd16NonArena(u32 a) {
    if (u8* p = nonArenaPtr(a, 2, false)) [[likely]] {
        u16 v;
        memcpy(&v, p, 2);
        return __builtin_bswap16(v);
    }
    return rdSlow(a, 2);
}
RT_PRESERVE_MOST u32 rd32NonArena(u32 a) {
    if (u8* p = nonArenaPtr(a, 4, false)) [[likely]] return ld32be(p);
    return rdSlow(a, 4);
}
RT_PRESERVE_MOST u64 rd64NonArena(u32 a) {
    if (u8* p = nonArenaPtr(a, 8, false)) [[likely]] {
        u64 v;
        memcpy(&v, p, 8);
        return __builtin_bswap64(v);
    }
    return (u64(rd32(a)) << 32) | rd32(a + 4);
}
RT_PRESERVE_MOST void wr8NonArena(u32 a, u32 v) {
    if (u8* p = nonArenaPtr(a, 1, true)) [[likely]] { *p = u8(v); return; }
    wrSlow(a, v, 1);
}
RT_PRESERVE_MOST void wr16NonArena(u32 a, u32 v) {
    if (u8* p = nonArenaPtr(a, 2, true)) [[likely]] {
        const u16 s = __builtin_bswap16(u16(v));
        memcpy(p, &s, 2);
        return;
    }
    wrSlow(a, v, 2);
}
RT_PRESERVE_MOST void wr32NonArena(u32 a, u32 v) {
    if (u8* p = nonArenaPtr(a, 4, true)) [[likely]] { st32be(p, v); return; }
    wrSlow(a, v, 4);
}
RT_PRESERVE_MOST void wr64NonArena(u32 a, u64 v) {
    if (u8* p = nonArenaPtr(a, 8, true)) [[likely]] {
        v = __builtin_bswap64(v);
        memcpy(p, &v, 8);
        return;
    }
    wr32(a, u32(v >> 32));
    wr32(a + 4, u32(v));
}
// RL-NX (Stage109): Dedicated VM-only helpers for rd*F/wr*F (caller already verified a - kVmStart < kVmLen).
RT_PRESERVE_MOST u32 rd8Vm(u32 a) {
    const u8* p = g_vmRead[(a - kVmStart) >> 12];
    if (p) [[likely]] return p[a & 0xFFFu];
    return rdSlow(a, 1);
}
RT_PRESERVE_MOST u32 rd16Vm(u32 a) {
    const u8* p = g_vmRead[(a - kVmStart) >> 12];
    const u32 off = a & 0xFFFu;
    if (p && off <= 0xFFEu) [[likely]] {
        u16 v;
        memcpy(&v, p + off, 2);
        return __builtin_bswap16(v);
    }
    return rdSlow(a, 2);
}
RT_PRESERVE_MOST u32 rd32Vm(u32 a) {
    const u8* p = g_vmRead[(a - kVmStart) >> 12];
    const u32 off = a & 0xFFFu;
    if (p && off <= 0xFFCu) [[likely]] return ld32be(p + off);
    return rdSlow(a, 4);
}
RT_PRESERVE_MOST u64 rd64Vm(u32 a) {
    const u8* p = g_vmRead[(a - kVmStart) >> 12];
    const u32 off = a & 0xFFFu;
    if (p && off <= 0xFF8u) [[likely]] {
        u64 v;
        memcpy(&v, p + off, 8);
        return __builtin_bswap64(v);
    }
    return (u64(rd32(a)) << 32) | rd32(a + 4);
}
RT_PRESERVE_MOST void wr8Vm(u32 a, u32 v) {
    u8* p = g_vmWrite[(a - kVmStart) >> 12];
    if (p && !RT_WATCH_HIT(a, 1)) [[likely]] { p[a & 0xFFFu] = u8(v); return; }
    wrSlow(a, v, 1);
}
RT_PRESERVE_MOST void wr16Vm(u32 a, u32 v) {
    u8* p = g_vmWrite[(a - kVmStart) >> 12];
    const u32 off = a & 0xFFFu;
    if (p && off <= 0xFFEu && !RT_WATCH_HIT(a, 2)) [[likely]] {
        const u16 s = __builtin_bswap16(u16(v));
        memcpy(p + off, &s, 2);
        return;
    }
    wrSlow(a, v, 2);
}
RT_PRESERVE_MOST void wr32Vm(u32 a, u32 v) {
    u8* p = g_vmWrite[(a - kVmStart) >> 12];
    const u32 off = a & 0xFFFu;
    if (p && off <= 0xFFCu && !RT_WATCH_HIT(a, 4)) [[likely]] { st32be(p + off, v); return; }
    wrSlow(a, v, 4);
}
RT_PRESERVE_MOST void wr64Vm(u32 a, u64 v) {
    u8* p = g_vmWrite[(a - kVmStart) >> 12];
    const u32 off = a & 0xFFFu;
    if (p && off <= 0xFF8u && !RT_WATCH_HIT(a, 8)) [[likely]] {
        v = __builtin_bswap64(v);
        memcpy(p + off, &v, 8);
        return;
    }
    wr32(a, u32(v >> 32));
    wr32(a + 4, u32(v));
}
#endif

// RL-NX (Stage103/107/109): register-native float quantized load/store for psqLdF/psqStF (L1-resident, preserve_most).
RT_PRESERVE_MOST PsPairF psqLoadQF(Ctx& c, u8* M, u32 a, bool w, u32 gqr) {
    const u32 type = (gqr >> 16) & 7;
    const u32 n = psqBytes(type, w);
#if defined(__SWITCH__)
    u8* p = fastPtrM(M, a, n, false);
#else
    (void)M;
    u8* p = psqHostPtr(a, n, false);
#endif
    if (p) [[likely]] {
        rl_pm.psqLdQ++;
        const float scale = s_quant.load[(gqr >> 24) & 0x3F];
        float p0, p1 = 1.0f;
        switch (type) {
        case 4: p0 = float(p[0]) * scale; if (!w) p1 = float(p[1]) * scale; break;
        case 5: p0 = float(ldBe16(p)) * scale; if (!w) p1 = float(ldBe16(p + 2)) * scale; break;
        case 6: p0 = float(s8(p[0])) * scale; if (!w) p1 = float(s8(p[1])) * scale; break;
        case 7: p0 = float(s16(ldBe16(p))) * scale; if (!w) p1 = float(s16(ldBe16(p + 2))) * scale; break;
        default: p0 = bflt(ld32be(p)); if (!w) p1 = bflt(ld32be(p + 4)); break;
        }
        return {p0, p1};
    }
    double t[2];
    psqLoadQv(c, a, w, gqr, t);
    return {float(t[0]), float(t[1])};
}
RT_PRESERVE_MOST void psqStoreQF(Ctx& c, u8* M, u32 a, bool w, u32 gqr, float p0, float p1) {
    const u32 type = gqr & 7, n = psqBytes(type, w);
    u8* const gp = g_gpCur;
    const bool pipe = (a & 0xFFFFFFF8u) == 0xCC008000u && gp < g_gpLimitP;
#if defined(__SWITCH__)
    u8* p = pipe ? gp : RT_WATCH_HIT(a, n) ? nullptr : fastPtrM(M, a, n, true);
#else
    (void)M;
    u8* p = pipe ? gp : RT_WATCH_HIT(a, n) ? nullptr : psqHostPtr(a, n, true);
#endif
    if (p) [[likely]] {
        rl_pm.psqStQ++;
        const float scale = s_quant.store[(gqr >> 8) & 0x3F];
        switch (type) {
        case 4: p[0] = quantizeF<u8>(p0, scale); if (!w) p[1] = quantizeF<u8>(p1, scale); break;
        case 5: stBe16(p, quantizeF<u16>(p0, scale)); if (!w) stBe16(p + 2, quantizeF<u16>(p1, scale)); break;
        case 6: p[0] = u8(quantizeF<s8>(p0, scale)); if (!w) p[1] = u8(quantizeF<s8>(p1, scale)); break;
        case 7: stBe16(p, u16(quantizeF<s16>(p0, scale))); if (!w) stBe16(p + 2, u16(quantizeF<s16>(p1, scale))); break;
        default: st32be(p, fbits(p0)); if (!w) st32be(p + 4, fbits(p1)); break;
        }
        if (pipe) {
            g_gpCur = gp + n;
            if (gp + n >= g_gpLimitP) gxGatherBurst();
        }
        return;
    }
    psqStoreQv(c, a, w, gqr, double(p0), double(p1));
}

}  // namespace rt

// --- save states ----------------------------------------------------------------------------
#include "savestate.h"
namespace rt {
void vmSaveState(state::Writer& w);
void vmLoadState(state::Reader& r);

void cpuSaveState(state::Writer& w) {
    w.section("CPU ");
    w.pod(s_spr);
    w.pod(s_tbOffset);
    vmSaveState(w);
}

void cpuLoadState(state::Reader& r) {
    r.section("CPU ");
    r.pod(s_spr);
    r.pod(s_tbOffset);
    // the guest's time base goes on from where it was saved (host time moved on by tbDelta)
    s_tbOffset = u64(s64(s_tbOffset) - r.tbDelta);
    vmLoadState(r);
}
}  // namespace rt
