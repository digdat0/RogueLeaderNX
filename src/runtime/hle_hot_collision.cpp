// RL-NX: Stage 42 collision group and resident quick path.
#include "funcs.h"
#include "runtime.h"
#include "native_span.h"
#include <array>
#include <atomic>
namespace rt {
bool hotMasterOn();bool hotFunctionDisabled(u32);
namespace {
std::atomic<bool> collisionOn{true};
bool disabled=false;
std::atomic<u64> calls{0},fallbacks{0};
bool enabled(){return hotMasterOn() && collisionOn.load(std::memory_order_relaxed) && !disabled;}
// RL-NX: Stage 42 candidate. Both endpoints on the same outside edge reject
// a segment. Ordered comparisons reproduce the PPC packed-CR test for NaNs.
bool segmentBoundsQuick(Ctx& c) {
    if (g_trace || RT_WATCHING() || c.gqr[0] || (g_irqPending && !g_oracleIo)) return false;
    const u8* threshold = arenaPtr(0x80096b80u); // RL-NX (Stage110): static SDA constant in MEM1.
    if (!threshold || c.f[1]!=s2d(ld32be(threshold))) return false;
    const u8* box=nativeSpan(c.r[3]+20,24,false);
    const u8* start=nativeSpan(c.r[4],12,false);
    const u8* delta=nativeSpan(c.r[5],12,false);
    if (!box || !start || !delta || nativeOverlap(start,12,delta,12) ||
        nativeOverlap(box,24,start,12) || nativeOverlap(box,24,delta,12)) return false;
    const float x=bflt(ld32be(start)), z=bflt(ld32be(start+8));
    const float endX=x+bflt(ld32be(delta)),endZ=z+bflt(ld32be(delta+8));
    const float minX=bflt(ld32be(box)),maxX=bflt(ld32be(box+12));
    const float minZ=bflt(ld32be(box+8)),maxZ=bflt(ld32be(box+20));
    const bool outside=(x<minX && endX<minX) || (x>maxX && endX>maxX) ||
                       (z<minZ && endZ<minZ) || (z>maxZ && endZ>maxZ);
    c.f[2]=c.ps1[2]=s2d(ld32be(box));
    c.r[3]=!outside;
    return true;
}

} // namespace
void hotCollisionTotals(const char* phase) {
    logf("hot-native","%s 7FC09B68 enabled=%d calls=%llu fallback=%llu",phase,enabled(),
         (unsigned long long)calls.load(),(unsigned long long)fallbacks.load());
}
void hotSlabBoot(); // RL-NX: Stage 46 shares the collision group.
void hotCollisionBoot(bool on){hotSlabBoot();disabled=hotFunctionDisabled(0x7fc09b68);collisionOn.store(on);}
void setHotCollision(bool on){collisionOn.store(on);hotCollisionTotals("collision");}
bool hotCollisionOn(){return collisionOn.load();}
void hle_SegmentBoundsHot(Ctx& c) {
#if defined(RL_NX_ORACLE)
    oracleProbe(0x7fc09b68,c);
#endif
    if(enabled() && segmentBoundsQuick(c)) {
        if(g_oracleIo)logf("hot-oracle","7FC09B68 ran native");
        else if(calls.fetch_add(1)==0)hotCollisionTotals("first native");
        return;
    }
    if(!g_oracleIo)fallbacks.fetch_add(1);
    f_7FC09B68_orig(c);
}
#if defined(RL_NX_ORACLE)
bool hotCollisionFixtureActive=false;
void hotCollisionOracleFrame(const Ctx& saved) {
    if(!enabled()) return;
    constexpr u32 base=0x8f040000,constant=0x80096b80;
    std::array<u8,0x400> previous;
    memcpy(previous.data(),arenaPtr(base),previous.size());
    const u32 beforeConstant=rd32(constant);
    memset(arenaPtr(base),0,previous.size());
    wr32(constant,0);
    Ctx fixture=saved;fixture.r[3]=base+0x100;fixture.r[4]=base+0x200;fixture.r[5]=base+0x300;
    fixture.f[1]=0;fixture.gqr[0]=0;
    wr32(fixture.r[3]+20,fbits(-1));wr32(fixture.r[3]+28,fbits(1));
    wr32(fixture.r[3]+40,fbits(1));wr32(fixture.r[4],fbits(-2));wr32(fixture.r[5],fbits(3));
    hotCollisionFixtureActive=true;oracleProbe(0x7fc09b68,fixture);hotCollisionFixtureActive=false;
    memcpy(arenaPtr(base),previous.data(),previous.size());wr32(constant,beforeConstant);
}
#endif
} // namespace rt
