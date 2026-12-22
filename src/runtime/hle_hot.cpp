#include <array>
// RL-NX: Stage 41. Native entry switches are sampled on the guest thread.
#include "funcs.h"
#include "runtime.h"
#include "native_span.h"
#include <atomic>
#include <cstdlib>

namespace rt {
namespace {
std::atomic<bool> master{false}, lightsOn{true};
bool lightDisabled = false;  // Set at boot, before any guest thread starts.
std::atomic<u64> lightCalls{0}, lightFallbacks{0};
bool lightEnabled() {
    return master.load(std::memory_order_relaxed) && lightsOn.load(std::memory_order_relaxed) && !lightDisabled;
}
bool addressDisabled(u32 target) {
    const char* cursor = std::getenv("R2_HOT_DISABLE");
    while (cursor && *cursor) {
        char* end = nullptr;
        const unsigned long value = std::strtoul(cursor, &end, 16);
        while (*end == ' ' || *end == '\t') ++end; // RL-NX: Stage 48 allow spaces around address tokens.
        if (cursor != end && value == target && (*end == ',' || *end == 0)) return true;
        cursor = std::strchr(cursor, ',');
        if (cursor) ++cursor;
    }
    return false;
}

// RL-NX: Stage 41. Resident lights whose GX load IDs are already cached.
// Resolve and inspect inputs before committing, so a pager miss or an IRQ on a
// taken loop edge can restart at the translated entry with the original state.
bool selectCachedLights(Ctx& c) {
    if (g_trace || RT_WATCHING() || c.gqr[0] || (g_irqPending && !g_oracleIo)) return false;
    constexpr u32 lights = 0x7fe05fe8u, sda = 0x8009ada0u;
    constexpr u32 globals = sda - 19460, coefficient = 0x8009ea20u - 15612;
    const u32 stack = c.r[1];
    if (!inArenaN(stack - 64, 72) || stack < 0x80000040u || stack >= 0x90000000u) return false;
    u8* frame = nativeSpan(stack - 64, 72, true);
    u8* shared = nativeSpan(globals, 56, true);
    const u8* scale = nativeSpan(coefficient, 4, false);
    if (!frame || !shared || !scale || nativeOverlap(frame, 72, shared, 56) ||
        nativeOverlap(frame, 72, scale, 4)) return false;
    const s32 count = s32(ld32be(shared + 52));
    const s32 limit = s32(ld32be(shared + 24));
    if (count > 256 || limit < 1 || limit > 8) return false;
    auto readable = [&](u32 address, u32 bytes) -> const u8* {
        const u8* p = nativeSpan(address, bytes, false);
        return p && !nativeOverlap(p, bytes, frame, 72) &&
            !nativeOverlap(p, bytes, shared + 12, 12) ? p : nullptr;
    };
    const u8* indices = count > 0 ? readable(lights + 20508, u32(count)) : nullptr;
    if (count > 0 && !indices) return false;
    // RL-NX (Stage128/129): Hoist cached light-ID table lookup out of inner loop & handle cache misses natively.
    // lights + 12 = 0x7FE05FF4 crosses the 4 KB page boundary at 0x7FE06000 (12 B for slots 0..5 + 4 B for slots 6..7),
    // so resolve the two single-page spans separately instead of one 16 B nativeSpan that always fails.
    u8* cachedLoW = nativeSpan(lights + 12u, 12u, true);
    if (cachedLoW && (nativeOverlap(cachedLoW, 12u, frame, 72) || nativeOverlap(cachedLoW, 12u, shared + 12, 12))) {
        cachedLoW = nullptr;
    }
    const u8* cachedLoR = cachedLoW ? cachedLoW : readable(lights + 12u, 12u);
    if (!cachedLoR) return false;
    u8* cachedHiW = nullptr;
    const u8* cachedHiR = nullptr;
    if (limit > 6) {
        cachedHiW = nativeSpan(lights + 24u, 4u, true);
        if (cachedHiW && (nativeOverlap(cachedHiW, 4u, frame, 72) || nativeOverlap(cachedHiW, 4u, shared + 12, 12))) {
            cachedHiW = nullptr;
        }
        cachedHiR = cachedHiW ? cachedHiW : readable(lights + 24u, 4u);
        if (!cachedHiR) return false;
    }
    struct LightMiss { u32 slot; u16 id; u32 bit; };
    LightMiss misses[8];
    u32 nMiss = 0;
    const u32 filter = ld32be(shared);
    const float multiplier = bflt(ld32be(scale));
    const float radius = bflt(d2s(c.f[1]));
    // RL-NX: The translated locals round their entry values to single.
    float result1 = radius, lane1 = bflt(d2s(c.ps1[1]));
    float result2 = bflt(d2s(c.f[2])), lane2 = bflt(d2s(c.ps1[2]));
    u32 rangeMask = 0, allMask = 0, lastFlagged = ~0u;
    u32 arg4 = 0x7fe00000u;
    s32 slot = 0;
    const u8* point = nullptr;
    float px = 0.f, py = 0.f, pz = 0.f; // RL-NX (Stage158): Hoist object position decode out of light loop.
    // RL-NX (Stage158): Pre-resolve the 6 VM pages covering lights+28..lights+80*255+96 (0x7FE06000..0x7FE0B000)
    // once per call to skip nativeSpan() + 2x nativeOverlap() on every iteration of the 256-light loop.
    constexpr u32 kLightPageBase = 0x7fe06000u;
    const u8* lightPages[6]{};
    for (unsigned p = 0; p < 6; ++p) {
        const u8* pg = nativeSpan(kLightPageBase + (p << 12), 4096u, false);
        if (pg && !nativeOverlap(pg, 4096u, frame, 72) && !nativeOverlap(pg, 4096u, shared + 12, 12)) {
            lightPages[p] = pg;
        }
    }
    for (s32 i = 0; i < count; ++i) {
        if (g_irqPending) {
            if (!g_oracleIo) return false;
            oracleSafepoint(); // RL-NX: Stage 41. The muted reference counts each taken edge.
        }
        const u32 recAddr = lights + 80u * indices[i] + 28u;
        const u32 pageOff = recAddr & 0xfffu;
        const u32 pageIdx = (recAddr - kLightPageBase) >> 12;
        const u8* record = (recAddr >= kLightPageBase && pageIdx < 6u && pageOff <= 4096u - 68u && lightPages[pageIdx])
                               ? (lightPages[pageIdx] + pageOff)
                               : readable(recAddr, 68);
        if (!record) return false;
        if (!(ld32be(record + 8) & filter)) continue;
        const u32 type = ld32be(record);
        if (type != 1 && type != 2 && type != 3) continue;
        const u32 bit = 1u << slot;
        if (type != 1) {
            if (!point) {
                point = readable(c.r[3], 12);
                if (!point) return false;
                px = bflt(ld32be(point));
                py = bflt(ld32be(point + 4));
                pz = bflt(ld32be(point + 8));
            }
            result2 = bflt(ld32be(record + 28));
            lane2 = bflt(ld32be(record + 32));
            const float dx = px - result2;
            const float dy = py - lane2;
            result1 = lane1 = pz - bflt(ld32be(record + 36));
            const float distance = fmaF(result1, result1, dx * dx) + dy * dy;
            const float reach = radius + multiplier * bflt(ld32be(record + 64));
            if (distance >= reach * reach) continue;
            rangeMask |= bit;
        }
        const u8* cached = (slot < 6) ? (cachedLoR + 2u * u32(slot)) : (cachedHiR + 2u * u32(slot - 6));
        if (cached[0] != record[12] || cached[1] != record[13]) {
            if ((slot < 6 && !cachedLoW) || (slot >= 6 && !cachedHiW)) return false;
            const u16 recId = u16((u32(record[12]) << 8) | u32(record[13]));
            misses[nMiss++] = LightMiss{u32(slot), recId, bit};
        }
        if (ld32be(record + 4) & 1u) lastFlagged = u32(slot);
        arg4 = bit;
        allMask |= bit;
        if (++slot >= limit) break;
    }
    // RL-NX: Frames and saved LR stay visible to the translated channel setter.
    u8* const memory = memBase();
    st32be(frame, stack);
    st32be(frame + 68, c.lr);
    wr64S(memory, stack - 8, dbits(c.f[31]));
    wr64S(memory, stack - 16, dbits(c.f[30]));
    for (unsigned i = 0; i != 7; ++i) st32be(frame + 20 + 4 * i, c.r[25 + i]);
    st32be(shared + 12, allMask);
    st32be(shared + 16, rangeMask);
    st32be(shared + 20, lastFlagged);
    c.r[1] = stack - 64;
    for (u32 m = 0; m < nMiss; ++m) {
        c.r[3] = misses[m].id;
        c.r[4] = misses[m].bit;
        c.lr = 0x7fd2f388u;
        f_800343D0(c);
        u8* dst = (misses[m].slot < 6u) ? (cachedLoW + 2u * misses[m].slot) : (cachedHiW + 2u * (misses[m].slot - 6u));
        dst[0] = u8(misses[m].id >> 8);
        dst[1] = u8(misses[m].id);
        if (misses[m].bit == arg4) arg4 = c.r[4];
    }
    c.r[4] = arg4;
    c.lr = 0x7fd2f3b8u;
    f_7FD2A4A0(c);
    const u32 current = c.r[1];
    for (unsigned i = 0; i != 7; ++i) c.r[25 + i] = rd32S(memory, current + 20 + 4 * i);
    c.f[31] = bdbl(rd64S(memory, current + 56));
    c.f[30] = bdbl(rd64S(memory, current + 48));
    c.lr = rd32S(memory, current + 68);
    c.r[1] = current + 64;
    c.f[1] = s2d(fbits(result1));
    c.ps1[1] = s2d(fbits(lane1));
    c.f[2] = s2d(fbits(result2));
    c.ps1[2] = s2d(fbits(lane2));
    c.ps1[31] = s2d(fbits(multiplier));
    return true;
}

} // namespace
void hotCollisionTotals(const char*); // RL-NX: Stage 42.
bool hotFunctionDisabled(u32 address) { return addressDisabled(address); }
void hotCullingTotals(const char*); // RL-NX: Stage 43.
void hotObjectsTotals(const char*); // RL-NX: Stage 45.
void hotDrawingTotals(const char*); void hotSlabTotals(const char*); // RL-NX: Stage 46.
void hotRanksTotals(const char*); void hotOtherGroupsTotals(const char*); // RL-NX: Stage 48.
void hotNativeTotals(const char* phase) {
    hotRanksTotals(phase);hotOtherGroupsTotals(phase);
    hotDrawingTotals(phase);hotSlabTotals(phase);
    hotObjectsTotals(phase);
    hotCullingTotals(phase);
    hotCollisionTotals(phase);
    logf("hot-native", "%s 7FD2F26C enabled=%d calls=%llu fallback=%llu", phase, lightEnabled(),
         (unsigned long long)lightCalls.load(std::memory_order_relaxed),
         (unsigned long long)lightFallbacks.load(std::memory_order_relaxed));
}
// RL-NX (Stage164): Expose master flag directly so hot-native TUs avoid cross-TU hotMasterOn() call per invocation.
std::atomic<bool> g_hotMaster{true};
void hotNativeBoot(bool on, bool lights) {
    lightDisabled = addressDisabled(0x7fd2f26c);
    master.store(on); g_hotMaster.store(on, std::memory_order_relaxed); lightsOn.store(lights);
    hotNativeTotals("boot");
}
void setHotMaster(bool on) { master.store(on); g_hotMaster.store(on, std::memory_order_relaxed); hotNativeTotals("master"); }
void setHotLights(bool on) { lightsOn.store(on); hotNativeTotals("lights"); }
bool hotMasterOn() { return g_hotMaster.load(std::memory_order_relaxed); } // RL-NX (Stage105B/164): avoid seq_cst barrier per hot-native call
bool hotLightsOn() { return lightsOn.load(); }
void hle_SelectCachedLights(Ctx& c) {
#if defined(RL_NX_ORACLE)
    oracleProbe(0x7fd2f26cu,c);
#endif
    if (lightEnabled() && selectCachedLights(c)) {
        if (g_oracleIo) logf("hot-oracle","7FD2F26C ran native");
        else if (lightCalls.fetch_add(1,std::memory_order_relaxed) == 0) {
            logf("hot-native","first native 7FD2F26C executed"); // RL-NX: Stage 43 name only the function that ran.
            hotNativeTotals("counters");
        }
        return;
    }
    if (!g_oracleIo) lightFallbacks.fetch_add(1,std::memory_order_relaxed);
    f_7FD2F26C_orig(c);
}
#if defined(RL_NX_ORACLE)
// RL-NX: Map the fixture's VM data onto unused arena pages so both oracle
// passes rebase it into their private memory. Restore every live mapping/byte.
bool hotLightFixtureActive = false;
void hotLightOracleFrame(const Ctx& saved) {
    if (!lightEnabled()) return;
    constexpr u32 base=0x8f030000, vm=0x7fe05000, count=8;
    constexpr u32 globals=0x8009ada0u-19460, scale=0x8009ea20u-15612;
    std::array<u8*,count> reads{},writes{};
    static std::array<u8,count*4096> prior;
    std::array<u8,56> priorGlobals;
    const u32 priorScale=rd32(scale);
    memcpy(priorGlobals.data(),arenaPtr(globals),priorGlobals.size());
    memcpy(prior.data(),arenaPtr(base),prior.size());
    memset(arenaPtr(base),0,prior.size());
    for (unsigned i=0;i<count;++i) {
        const unsigned page=((vm-kVmStart)>>12)+i;
        reads[i]=g_vmRead[page]; writes[i]=g_vmWrite[page];
        g_vmRead[page]=g_vmWrite[page]=arenaPtr(base+i*4096);
    }
    constexpr u32 table=0x7fe05fe8;
    wr32(0x7fe05ce8,~0u); // Channel state has no pending GX change.
    wr32(globals,1); wr32(globals+52,2); wr32(globals+24,8);
    wr32(scale,fbits(1.0f));
    wr8(table+20508,0); wr8(table+20509,1);
    for (unsigned i=0;i<2;++i) {
        const u32 rec=table+i*80+28;
        wr32(rec,i+1);wr32(rec+4,1);wr32(rec+8,1);
        wr16(rec+12,i+11);wr16(table+12+2*i,i+11);
        wr32(rec+64,fbits(4.0f));
    }
    Ctx fixture=saved;
    fixture.r[1]=base+0x7000; fixture.r[2]=0x8009ea20; fixture.r[13]=0x8009ada0;
    fixture.r[3]=base+0x6800; fixture.f[1]=1; fixture.f[2]=2;
    fixture.ps1[1]=1;fixture.ps1[2]=2;fixture.gqr[0]=0;fixture.lr=0x7fc12340;
    hotLightFixtureActive=true;
    oracleProbe(0x7fd2f26c,fixture);
    hotLightFixtureActive=false;
    for (unsigned i=0;i<count;++i) {
        const unsigned page=((vm-kVmStart)>>12)+i;
        g_vmRead[page]=reads[i];g_vmWrite[page]=writes[i];
    }
    memcpy(arenaPtr(base),prior.data(),prior.size());
    memcpy(arenaPtr(globals),priorGlobals.data(),priorGlobals.size());
    wr32(scale,priorScale);
}
#endif
} // namespace rt

