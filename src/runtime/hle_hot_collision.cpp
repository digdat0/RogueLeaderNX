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
// RL-NX (Stage150): why SegmentBounds (7FC09B68) declines, cumulative (game thread only, relaxed load+store).
// 0 calls, 1 trace/watch/irq, 2 GQR0 set, 3 f1 is not the threshold constant, 4 spans/overlap.
std::atomic<u64> s_boundsWhy[5];
inline bool boundsWhy(unsigned k){s_boundsWhy[k].store(s_boundsWhy[k].load(std::memory_order_relaxed)+1,std::memory_order_relaxed);return false;}
// RL-NX (Stage151): the f1 != threshold path of f_7FC09B68_orig, transcribed from the generated code: 64-byte
// frame, normalize the end point (7FC90D50), then the moving-box slab test (7FCA8518) with the same register state.
bool segmentBoundsSlow(Ctx& c) {
    const u32 sp=c.r[1];
    if (sp<0x80000048u || sp>0x8ffffff8u) return false;
    u8* frame=nativeSpan(sp-64,64,true);
    const u8* box=nativeSpan(c.r[3]+20,24,false);
    const u8* start=nativeSpan(c.r[4],12,false);
    const u8* delta=nativeSpan(c.r[5],12,false);
    const u8* constant=nativeSpan(0x80090008u,4,false);
    if (!frame || !box || !start || !delta || !constant || nativeOverlap(frame,64,box,24) ||
        nativeOverlap(frame,64,start,12) || nativeOverlap(frame,64,delta,12) || nativeOverlap(frame,64,constant,4)) return false;
    u8* const M=memBase();
    const u32 r29=c.r[3],r31=c.lr,r1=sp-64;
    const double f4=s2d(rd32F(M,0x80096b80u)),f15=c.f[1];
    const float f3=bflt(rd32F(M,r29+40));
    st32be(frame,sp);
    st32be(frame+8,c.r[29]);st32be(frame+12,c.r[30]);st32be(frame+16,c.r[31]);
    wr64S(M,r1+24,dbits(c.f[14]));wr64S(M,r1+32,dbits(c.f[15]));
    double f0=s2d(rd32F(M,c.r[4])),f2=s2d(rd32F(M,c.r[4]+8));
    wr32S(M,r1+44,d2s(f4));wr32S(M,r1+40,d2s(f0));wr32S(M,r1+48,d2s(f2));
    f0=s2d(rd32F(M,c.r[5]));f2=s2d(rd32F(M,c.r[5]+8));
    double p0=f0,p1=c.ps1[1];
    wr32S(M,r1+56,d2s(f4));wr32S(M,r1+52,d2s(f0));wr32S(M,r1+60,d2s(f2));
    c.lr=0x7FC09C38u;c.r[1]=r1;c.r[3]=r1+52;f_7FC90D50(c);
    double f1=c.f[1];
    const u8 cr0=fcmpvN(f1,f4);
    if (cr0&2) {
        const auto q=psqLd(c,M,0x80090008u,true,0u);f1=q.a;p1=q.b;
        f0=p1;p0=p1;wr32S(M,c.r[1]+56,d2s(f0));
    }
    const u32 r1b=c.r[1];
    c.r[3]=r1b+40;c.r[4]=r1b+52;c.r[5]=r29+20;c.r[6]=r29+32;
    c.r[29]=r29;c.r[30]=0x80090000u;c.r[31]=r31;
    c.f[0]=f0;c.f[1]=f1;c.f[2]=f15;c.f[3]=s2d(fbits(f3));c.f[4]=f4;c.f[14]=f4;c.f[15]=f15;
    c.ps1[0]=p0;c.ps1[1]=p1;c.ps1[3]=s2d(fbits(f3));c.ps1[4]=f4;c.cr[0]=cr0;
    c.lr=0x7FC09C64u;f_7FCA8518(c);
    const u32 r1c=c.r[1];
    c.f[14]=bdbl(rd64S(M,r1c+24));c.f[15]=bdbl(rd64S(M,r1c+32));
    c.lr=c.r[31];
    {const u8* q=stackPtr(M,r1c+8);c.r[29]=ld32be(q);c.r[30]=ld32be(q+4);c.r[31]=ld32be(q+8);}
    c.r[1]=r1c+64;
    return true;
}
bool segmentBoundsQuick(Ctx& c) {
    boundsWhy(0);  // RL-NX (Stage150)
    if (g_trace || RT_WATCHING() || (g_irqPending && !g_oracleIo)) return boundsWhy(1);
    if (c.gqr[0]) return boundsWhy(2);
    const u8* threshold = arenaPtr(0x80096b80u); // RL-NX (Stage110): static SDA constant in MEM1.
    if (!threshold) return boundsWhy(4);
    if (c.f[1]!=s2d(ld32be(threshold))) { boundsWhy(3); return segmentBoundsSlow(c) || boundsWhy(4); }  // RL-NX (Stage151): 3 now counts slow-path calls
    const u8* box=nativeSpan(c.r[3]+20,24,false);
    const u8* start=nativeSpan(c.r[4],12,false);
    const u8* delta=nativeSpan(c.r[5],12,false);
    if (!box || !start || !delta || nativeOverlap(start,12,delta,12) ||
        nativeOverlap(box,24,start,12) || nativeOverlap(box,24,delta,12)) return boundsWhy(4);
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
// RL-NX (Stage150): SegmentBounds decline reasons for perfmon_switch.cpp [pm-150] (5 values, s_boundsWhy order).
extern "C" void rlnxSegmentBoundsWhy(uint64_t* out){for(unsigned i=0;i<5;++i)out[i]=s_boundsWhy[i].load(std::memory_order_relaxed);}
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
        else { const u64 n = calls.load(std::memory_order_relaxed); calls.store(n + 1u, std::memory_order_relaxed); if (n == 0) hotCollisionTotals("first native"); } // RL-NX (Stage162)
        return;
    }
    if(!g_oracleIo) fallbacks.store(fallbacks.load(std::memory_order_relaxed) + 1u, std::memory_order_relaxed); // RL-NX (Stage162)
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
