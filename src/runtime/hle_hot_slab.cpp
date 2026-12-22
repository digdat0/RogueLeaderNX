// RL-NX: Stage 46. Guarded native entry, translated fallback and diagnostic counters.
#include "funcs.h"
#include "runtime.h"
#include "native_span.h"
#include <array>
#include <atomic>
#include <cmath>
#include <utility>
namespace rt {
bool hotMasterOn();bool hotFunctionDisabled(u32);bool hotCollisionOn();
namespace {
bool disabled=false;std::atomic<u64> calls{0},fallbacks{0};
bool enabled(){return hotMasterOn() && hotCollisionOn() && !disabled;}
// RL-NX: Stage 46. Three-axis slab clipping, with the original
// rounded stack arrays passed to the translated contact-point helper.
bool movingBoxSlab(Ctx& c) {
    if(g_trace || RT_WATCHING() || c.gqr[0] || (g_irqPending && !g_oracleIo))return false;
    const u32 sp=c.r[1];
    if(sp<0x800000f0u || sp>0x8ffffff8u)return false;
    // RL-NX (Stage162): Defer stack span resolution and 23 below-SP stack stores until intersects (or g_oracleIo).
    u8* stack = g_oracleIo ? nativeSpan(sp-240,248,true) : nullptr;
    const u8* constants=arenaPtr(0x80098fe4u); // RL-NX (Stage110): static SDA constants in MEM1.
    const std::array<u32,4> addresses={c.r[3],c.r[4],c.r[5],c.r[6]};
    std::array<const u8*,4> operands{};
    if((g_oracleIo && (!stack || nativeOverlap(stack,248,constants,16))) || !constants)return false;
    for(unsigned i=0;i<4;++i){
        operands[i]=nativeSpan(addresses[i],12,false);
        if(!operands[i] || (stack && nativeOverlap(stack,248,operands[i],12)))return false;
        for(unsigned j=0;j<3;++j)if(!std::isfinite(bflt(ld32be(operands[i]+4*j))))return false;
    }
    const float scale=bflt(d2s(c.f[1])),radius=bflt(d2s(c.f[2]));
    const float zero=bflt(ld32be(constants)),one=bflt(ld32be(constants+8)),half=bflt(ld32be(constants+12));
    if(!std::isfinite(scale) || !std::isfinite(radius) || !std::isfinite(zero) ||
       !std::isfinite(one) || !std::isfinite(half))return false;
    std::array<float,3> movement,difference,center,relative,halfSize;
    for(unsigned i=0;i<3;++i){
        movement[i]=bflt(ld32be(operands[1]+4*i))*scale;
        const float minimum=bflt(ld32be(operands[2]+4*i));
        difference[i]=bflt(ld32be(operands[3]+4*i))-minimum;
        center[i]=fmaF(difference[i],half,minimum);
        relative[i]=bflt(ld32be(operands[0]+4*i))-center[i];
        halfSize[i]=half*difference[i];
        if(!std::isfinite(movement[i]) || !std::isfinite(difference[i]) || !std::isfinite(center[i]) ||
           !std::isfinite(relative[i]) || !std::isfinite(halfSize[i]) || !std::isfinite(radius+halfSize[i]))return false;
    }
    float entry=zero,exit=one;u32 face=0;
    bool intersects=true;unsigned tested=0;
    for(unsigned axis=0;axis<3;++axis){
        if(g_irqPending){if(!g_oracleIo)return false;oracleSafepoint();} // RL-NX: muted loop edge.
        tested=axis+1;
        const float extent=radius+halfSize[axis],position=relative[axis],delta=movement[axis];
        if(delta==zero){
            intersects=position<=extent && position>=-extent;
        }else{
            float fraction=(extent-position)/delta;
            if(delta<zero){
                if(fraction>exit)intersects=false;
                else{
                    if(fraction>entry){entry=fraction;face=axis+1;}
                    fraction=(-extent-position)/delta;
                    if(fraction<entry)intersects=false;
                    else if(fraction<exit)exit=fraction;
                }
            }else{
                if(fraction<entry)intersects=false;
                else{
                    if(fraction<exit)exit=fraction;
                    fraction=(-extent-position)/delta;
                    if(fraction>exit)intersects=false;
                    else if(fraction>entry){entry=fraction;face=0u-(axis+1);}
                }
            }
        }
        if(!intersects)break;
    }
    if(g_irqPending && !g_oracleIo)return false;
    const u32 frameAddress=sp-128;
    // RL-NX (Stage162): On non-oracle !intersects reject, c.r[1] is unchanged so the 23 stores to [sp-128..sp+4]
    // are dead below-SP red-zone. Skip stack resolution and all 23 stores!
    if(!intersects && !g_oracleIo) [[likely]] {
        c.f[1]=c.ps1[1]=s2d(fbits(difference[2]));c.f[2]=c.ps1[2]=s2d(fbits(center[2]));
        c.r[3]=0;c.r[4]=frameAddress+68;
        return true;
    }
    if (!stack) {
        stack = nativeSpan(sp-240,248,true);
        if (!stack || nativeOverlap(stack,248,constants,16)) return false;
        for(unsigned i=0;i<4;++i) if(nativeOverlap(stack,248,operands[i],12)) return false;
    }
    u8* frame=stack+112;
    st32be(frame,sp);st32be(frame+132,c.lr);
    for(unsigned i=0;i<3;++i){
        st32be(frame+32+4*i,fbits(movement[i]));st32be(frame+44+4*i,fbits(difference[i]));
        st32be(frame+56+4*i,fbits(center[i]));
    }
    for(unsigned i=0;i<tested;++i){
        st32be(frame+68+4*i,fbits(halfSize[i]));st32be(frame+80+4*i,fbits(movement[i]));
        st32be(frame+92+4*i,fbits(relative[i]));
    }
    st32be(frame+116,fbits(entry));st32be(frame+120,face);
    c.f[1]=c.ps1[1]=s2d(fbits(difference[2]));c.f[2]=c.ps1[2]=s2d(fbits(center[2]));
    if(intersects){
        c.r[1]=frameAddress;c.r[3]=frameAddress+92;c.r[4]=frameAddress+80;
        c.r[5]=frameAddress+68;c.r[6]=frameAddress+104;c.r[7]=frameAddress+116;c.r[8]=frameAddress+120;
        c.f[1]=s2d(fbits(radius));c.lr=0x7fca8724;
        f_7FCA7980(c);
        c.f[1]=s2d(d2s(c.f[1]));c.ps1[1]=s2d(d2s(c.ps1[1]));
        c.f[2]=s2d(d2s(c.f[2]));c.ps1[2]=s2d(d2s(c.ps1[2]));
        c.lr=rd32S(memBase(),c.r[1]+132);c.r[1]+=128;
    }else{
        c.r[3]=0;c.r[4]=frameAddress+68;
    }
    return true;
}

} // namespace
void hotSlabTotals(const char* phase){
    logf("hot-native","%s 7FCA8518 enabled=%d calls=%llu fallback=%llu",phase,enabled(),
         (unsigned long long)calls.load(),(unsigned long long)fallbacks.load());
}
void hotSlabBoot(){disabled=hotFunctionDisabled(0x7fca8518);}
void hle_MovingBoxSlabHot(Ctx& c){
#if defined(RL_NX_ORACLE)
    oracleProbe(0x7fca8518,c);
#endif
    if(enabled() && movingBoxSlab(c)){
        if(g_oracleIo)logf("hot-oracle","7FCA8518 ran native");
        else {
            // RL-NX (Stage162): Plain relaxed load+store replaces LL/SC fetch_add on Cortex-A57.
            const u64 n = calls.load(std::memory_order_relaxed);
            calls.store(n + 1u, std::memory_order_relaxed);
            if (n == 0) hotSlabTotals("first native");
        }
        return;
    }
    if(!g_oracleIo) fallbacks.store(fallbacks.load(std::memory_order_relaxed) + 1u, std::memory_order_relaxed);
    f_7FCA8518_orig(c);
}

#if defined(RL_NX_ORACLE)
bool hotSlabFixtureActive=false;
void hotSlabOracleFrame(const Ctx& saved){
    if(!enabled())return;
    constexpr u32 base=0x8f090000,constants=0x80098fe4;
    static std::array<u8,0x6000> prior;std::array<u8,16> priorConstants;
    memcpy(prior.data(),arenaPtr(base),prior.size());memcpy(priorConstants.data(),arenaPtr(constants),16);
    memset(arenaPtr(base),0,prior.size());wr32(constants,fbits(0));wr32(constants+8,fbits(1));wr32(constants+12,fbits(.5f));
    Ctx c=saved;c.r[1]=base+0x5000;c.r[2]=0x8009ea20;c.r[13]=0x8009ada0;c.gqr[0]=0;c.lr=0x7fc12340;
    for(unsigned i=0;i<4;++i)c.r[3+i]=base+0x1000*(i+1);
    c.f[1]=1;c.f[2]=.125;wr32(c.r[4],fbits(1));
    for(unsigned i=0;i<3;++i){wr32(c.r[5]+4*i,fbits(-1));wr32(c.r[6]+4*i,fbits(1));}
    hotSlabFixtureActive=true;oracleProbe(0x7fca8518,c);hotSlabFixtureActive=false;
    memcpy(arenaPtr(base),prior.data(),prior.size());memcpy(arenaPtr(constants),priorConstants.data(),16);
}
#endif
} // namespace rt
