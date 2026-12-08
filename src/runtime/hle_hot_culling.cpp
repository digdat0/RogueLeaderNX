// RL-NX: Stage 43. Resident culling, with original fallbacks and per-function counters.
#include "funcs.h"
#include "runtime.h"
#include "native_span.h"
#include <array>
#include <atomic>
#include <cmath> // RL-NX: Stage 43 finite guards and absolute projections.
#if defined(__aarch64__)
#include <arm_neon.h>
#endif
namespace rt {
bool hotMasterOn();bool hotFunctionDisabled(u32);
namespace {
std::atomic<bool> groupOn{true};
// RL-NX: Stage 43. Plane tests keep the PPC operation order and the live PS1
// halves of restored nonvolatile FPRs. Dead leaf frames can be omitted only
// when they do not alias any operand.
bool finiteWords(const u8* p,unsigned count) {
    for(unsigned i=0;i<count;++i)if(!std::isfinite(bflt(ld32be(p+4*i)))) return false;
    return true;
}
bool sphereCull(Ctx& c) {
    if(c.r[1]<0x80000000u+48 || c.r[1]>=0x90000000u)return false; // RL-NX: cached guest stack only.
    if(g_trace || RT_WATCHING() || c.gqr[0] || (g_irqPending && !g_oracleIo) || !std::isfinite(c.f[1])) return false;
    const u8* view=nativeSpan(c.r[3],104,false);
    const u8* point=nativeSpan(c.r[4],12,false);
    u8* frame=nativeSpan(c.r[1]-48,48,true);
    if(!view || !point || !frame || nativeOverlap(frame,48,view,104) || nativeOverlap(frame,48,point,12) ||
       !finiteWords(view+32,18) || !finiteWords(point,3)) return false;
    const float x=bflt(ld32be(point)),y=bflt(ld32be(point+4)),z=bflt(ld32be(point+8));
    c.f[2]=s2d(fbits(z));c.ps1[2]=1.0;
    for(unsigned i=14;i<=18;++i)c.ps1[i]=s2d(d2s(c.ps1[i]));
    bool accepted=!(z<bflt(ld32be(view+100)));
    if(accepted) {
        std::array<bool,4> outside;
        for(unsigned i=0;i<4;++i) {
            const u8* plane=view+32+16*i;
            const float xy=bflt(ld32be(plane))*x+bflt(ld32be(plane+4))*y;
            const float value=xy+bflt(ld32be(plane+8))*z;
            const float boundary=bflt(ld32be(plane+12))-bflt(d2s(c.f[1]));
            outside[i]=value<boundary;
        }
        c.ps1[14]=s2d(fbits(bflt(ld32be(view+60))-bflt(d2s(c.f[1]))));
        c.ps1[15]=s2d(ld32be(view+76));
        c.ps1[16]=s2d(fbits(bflt(ld32be(view+76))-bflt(d2s(c.f[1]))));
        c.ps1[17]=s2d(ld32be(view+92));
        c.ps1[18]=s2d(fbits(bflt(ld32be(view+92))-bflt(d2s(c.f[1]))));
        for(bool outsidePlane:outside)accepted=accepted&&!outsidePlane;
    }
    c.r[3]=accepted;
    return true;
}

bool boxCull(Ctx& c) {
    if(c.r[1]<0x80000000u+72 || c.r[1]>=0x90000000u)return false; // RL-NX: cached guest stack only.
    if(g_trace || RT_WATCHING() || c.gqr[0] || (g_irqPending && !g_oracleIo)) return false;
    const u8* view=nativeSpan(c.r[3],112,false);
    const u8* point=nativeSpan(c.r[4],12,false);
    const u8* edges=nativeSpan(c.r[5],36,false);
    u8* frame=nativeSpan(c.r[1]-72,72,true);
    if(!view || !point || !edges || !frame || nativeOverlap(frame,72,view,112) ||
       nativeOverlap(frame,72,point,12) || nativeOverlap(frame,72,edges,36) ||
       !finiteWords(view+32,20) || !finiteWords(point,3) || !finiteWords(edges,9)) return false;
    const float x=bflt(ld32be(point)),y=bflt(ld32be(point+4)),z=bflt(ld32be(point+8));
    Ctx output=c;
    output.f[1]=s2d(fbits(z));output.ps1[1]=1.0;
    output.ps1[14]=s2d(d2s(output.ps1[14]));output.ps1[15]=s2d(d2s(output.ps1[15]));
    for(unsigned i=0;i<3;++i) {output.ps1[16+2*i]=s2d(ld32be(edges+12*i+4));output.ps1[17+2*i]=1.0;}
    bool accepted=!(z<bflt(ld32be(view+100)));
    unsigned planeIndex=0;
    if(accepted) {
        for(;planeIndex<4;++planeIndex) {
            if(g_irqPending) { if(!g_oracleIo)return false;oracleSafepoint(); } // RL-NX: Stage 43 muted oracle edge.
            const u8* plane=view+32+16*planeIndex;
            const float a=bflt(ld32be(plane)),b=bflt(ld32be(plane+4));
            const float d=bflt(ld32be(plane+12)),az=bflt(ld32be(plane+8));
            std::array<float,3> projections;
            for(unsigned j=0;j<3;++j) {
                const u8* edge=edges+12*j;
                const float xy=a*bflt(ld32be(edge))+b*bflt(ld32be(edge+4));
                projections[j]=std::fabs(xy+az*bflt(ld32be(edge+8)));
            }
            const float radius=(projections[0]+projections[1])+projections[2];
            const float center=(a*x+b*y)+az*z;
            output.ps1[14]=s2d(fbits(d));output.ps1[15]=s2d(fbits(d-radius));
            if(center<d-radius) {accepted=false;++planeIndex;break;}
        }
    }
    output.f[2]=s2d(ld32be(view+32+16*planeIndex));
    output.ps1[2]=s2d(ld32be(view+36+16*planeIndex));
    output.r[3]=accepted;
    c=output;
    return true;
}

// RL-NX: Stage 43. Transform the sphere/OBB once, then call the same native
// leaf tests. Any unsupported arithmetic or operand alias rejects before writes.
bool objectCull(Ctx& c) {
    if(g_trace || RT_WATCHING() || c.gqr[0] || (g_irqPending && !g_oracleIo)) return false;
    const u32 sp=c.r[1],viewAddress=c.r[3];
    const u8* object=nativeSpan(c.r[4]+32,4,false);
    u8* frame=nativeSpan(sp-208,216,true);
    if(!object || !frame || sp<0x800000d0u || sp>=0x90000000u || nativeOverlap(frame,216,object,4)) return false;
    const u32 boundsAddress=ld32be(object);
    if(!boundsAddress) {
        st32be(frame+212,c.lr);c.r[3]=1;
        c.f[1]=s2d(d2s(c.f[1]));c.ps1[1]=s2d(d2s(c.ps1[1]));
        for(unsigned i:{27u,29u,30u,31u})c.ps1[i]=s2d(d2s(c.ps1[i]));
        return true;
    }
    const u8* bounds=nativeSpan(boundsAddress,64,false);
    const u8* matrix=nativeSpan(c.r[5],48,false);
    const u8* view=nativeSpan(viewAddress,112,false);
    const u8* coefficient=nativeSpan(0x8009aaD8u,4,false); // r2-16200.
    if(!bounds || !matrix || !view || !coefficient ||
       nativeOverlap(frame,216,bounds,64) || nativeOverlap(frame,216,matrix,48) ||
       nativeOverlap(frame,216,view,112) || nativeOverlap(frame,216,coefficient,4) ||
       !finiteWords(bounds,16) || !finiteWords(matrix,12) || !finiteWords(view+32,20)) return false;
    std::array<std::array<float,3>,5> vectors;
    constexpr unsigned offsets[]={0,16,28,40,52};
#if defined(__aarch64__)
    // RL-NX: Three transform rows share one NEON multiply/fused-add sequence.
    std::array<std::array<float,4>,4> columns{};
    for(unsigned row=0;row<3;++row)for(unsigned col=0;col<4;++col)
        columns[col][row]=bflt(ld32be(matrix+16*row+4*col));
    const auto cx=vld1q_f32(columns[0].data()),cy=vld1q_f32(columns[1].data());
    const auto cz=vld1q_f32(columns[2].data()),ct=vld1q_f32(columns[3].data());
    for(unsigned i=0;i<5;++i) {
        const float x=bflt(ld32be(bounds+offsets[i])),y=bflt(ld32be(bounds+offsets[i]+4));
        const float z=bflt(ld32be(bounds+offsets[i]+8));
        const auto lane0=vfmaq_n_f32(vmulq_n_f32(cx,x),cz,z);
        const auto lane1=i<2?vfmaq_n_f32(vmulq_n_f32(cy,y),ct,1.0f):
            vfmaq_n_f32(vmulq_n_f32(cy,y),vdupq_n_f32(0.0f),z);
        std::array<float,4> result;vst1q_f32(result.data(),vaddq_f32(lane0,lane1));
        for(unsigned row=0;row<3;++row) {
            if(!std::isfinite(result[row])) return false;
            vectors[i][row]=result[row];
        }
    }
#else
    for(unsigned i=0;i<5;++i)for(unsigned row=0;row<3;++row) {
        const float x=bflt(ld32be(bounds+offsets[i])),y=bflt(ld32be(bounds+offsets[i]+4));
        const float z=bflt(ld32be(bounds+offsets[i]+8));
        const u8* m=matrix+16*row;
        const float lane0=fmaF(z,bflt(ld32be(m+8)),x*bflt(ld32be(m)));
        const float lane1=i<2?fmaF(1.0f,bflt(ld32be(m+12)),y*bflt(ld32be(m+4))):
            fmaF(z,0.0f,y*bflt(ld32be(m+4)));
        vectors[i][row]=lane0+lane1;
        if(!std::isfinite(vectors[i][row])) return false;
    }
#endif
    const float radius=bflt(ld32be(bounds+12));
    const float rz=float(double(radius)*double(bflt(ld32be(matrix+32))));
    const float matrixY=bflt(ld32be(matrix+16)); // RL-NX: retain across possible leaf fallback/IRQ.
    const float ry=float(double(radius)*double(matrixY));
    const float rx=float(double(radius)*double(bflt(ld32be(matrix))));
    double squared=rsingle(double(rx)*double(rx));
    squared=rsingle(fma_(ry,ry,squared));squared=rsingle(fma_(rz,rz,squared));
    if(!(squared>0) || !std::isfinite(squared)) return false;
    const double transformedRadius=fres(frsqrte(squared));
    const float scale=bflt(ld32be(coefficient));
    const float sphereRadius=float(double(scale)*transformedRadius);
    if(!std::isfinite(sphereRadius)) return false;
    u8* own=frame+72;
    st32be(own,sp);st32be(own+140,c.lr);
    for(unsigned i=0;i<5;++i)wr64S(memBase(),sp-136+96+8*i,dbits(c.f[27+i]));
    for(unsigned i=0;i<3;++i)st32be(own+84+4*i,c.r[29+i]);
    constexpr unsigned stackOffsets[]={68,56,20,32,44};
    for(unsigned i=0;i<5;++i)for(unsigned j=0;j<3;++j)st32be(own+stackOffsets[i]+4*j,fbits(vectors[i][j]));
    c.r[1]=sp-136;c.r[3]=viewAddress;c.r[4]=sp-68;c.f[1]=s2d(fbits(sphereRadius));
    c.lr=0x7fd29528;
    hle_SphereCullHot(c);
    const bool sphereAccepted=(c.r[3]&255u)!=0;
    if(sphereAccepted) {
        c.r[3]=viewAddress;c.r[4]=sp-80;c.r[5]=sp-116;c.lr=0x7fd2954c;
        hle_BoxCullHot(c);
    } else c.r[3]=0;
    c.ps1[1]=sphereAccepted?c.ps1[1]:s2d(fbits(sphereRadius));
    c.ps1[27]=s2d(fbits(rz));c.ps1[28]=transformedRadius;c.ps1[29]=s2d(fbits(ry));
    c.ps1[30]=s2d(fbits(matrixY));c.ps1[31]=s2d(fbits(scale));
    for(unsigned i=0;i<5;++i)c.f[27+i]=bdbl(rd64S(memBase(),sp-136+96+8*i));
    for(unsigned i=0;i<3;++i)c.r[29+i]=ld32be(own+84+4*i);
    c.lr=ld32be(own+140);c.r[1]=sp;
    return true;
}

struct Entry {
    u32 address;bool (*native)(Ctx&);void (*translated)(Ctx&);
    bool disabled=false;std::atomic<u64> calls{0},fallbacks{0};
};
Entry entries[]={
{0x7fd2900cu,sphereCull,f_7FD2900C_orig},
{0x7fd29220u,boxCull,f_7FD29220_orig},
{0x7fd2934cu,objectCull,f_7FD2934C_orig}
};
bool enabled(const Entry& entry){return hotMasterOn() && groupOn.load(std::memory_order_relaxed) && !entry.disabled;}
void note(const char* phase,const Entry& entry){
    logf("hot-native","%s %08X enabled=%d calls=%llu fallback=%llu",phase,entry.address,enabled(entry),
         (unsigned long long)entry.calls.load(),(unsigned long long)entry.fallbacks.load());
}
void run(unsigned index,Ctx& c){
    auto& entry=entries[index];
#if defined(RL_NX_ORACLE)
    oracleProbe(entry.address,c);
#endif
    if(enabled(entry) && entry.native(c)){
        if(g_oracleIo)logf("hot-oracle","%08X ran native",entry.address);
        else { const u64 prev=entry.calls.load(std::memory_order_relaxed); entry.calls.store(prev+1,std::memory_order_relaxed); if(prev==0) [[unlikely]] note("first native",entry); }
        return;
    }
    if(!g_oracleIo)entry.fallbacks.store(entry.fallbacks.load(std::memory_order_relaxed)+1,std::memory_order_relaxed);
    entry.translated(c);
}
} // namespace
void hotCullingTotals(const char* phase){for(const auto& entry:entries)note(phase,entry);}
void hotCullingBoot(bool on){for(auto& entry:entries)entry.disabled=hotFunctionDisabled(entry.address);groupOn.store(on);}
void setHotCulling(bool on){groupOn.store(on);hotCullingTotals("culling");}
bool hotCullingOn(){return groupOn.load();}
void hle_SphereCullHot(Ctx& c){run(0,c);}
void hle_BoxCullHot(Ctx& c){run(1,c);}
void hle_ObjectCullHot(Ctx& c){run(2,c);}

#if defined(RL_NX_ORACLE)
bool hotCullingFixtureActive=false;
void hotCullingOracleFrame(const Ctx& saved){
    if(!hotMasterOn() || !groupOn.load())return;
    constexpr u32 base=0x8f050000,coefficient=0x8009aad8;
    static std::array<u8,0x5000> prior;
    memcpy(prior.data(),arenaPtr(base),prior.size());const u32 priorCoefficient=rd32(coefficient);
    memset(arenaPtr(base),0,prior.size());wr32(coefficient,fbits(1));
    const u32 view=base+0x100,point=base+0x200,edges=base+0x300;
    const u32 object=base+0x400,bounds=base+0x500,matrix=base+0x600;
    wr32(view+100,fbits(-100));wr32(object+32,bounds);wr32(bounds+12,fbits(1));
    for(unsigned i=0;i<4;++i){wr32(view+32+16*i,fbits(1));wr32(view+44+16*i,fbits(-100));}
    for(unsigned i=0;i<3;++i){wr32(edges+16*i,fbits(1));wr32(bounds+28+16*i,fbits(1));wr32(matrix+20*i,fbits(1));}
    hotCullingFixtureActive=true;
    for(auto& entry:entries){
        Ctx fixture=saved;fixture.r[1]=base+0x4000;fixture.r[2]=0x8009ea20;fixture.r[13]=0x8009ada0;
        fixture.gqr[0]=0;fixture.f[1]=1;fixture.lr=0x7fc12340;fixture.r[3]=view;fixture.r[4]=point;fixture.r[5]=edges;
        if(entry.address==0x7fd2934c){fixture.r[4]=object;fixture.r[5]=matrix;}
        oracleProbe(entry.address,fixture);
    }
    hotCullingFixtureActive=false;
    memcpy(arenaPtr(base),prior.data(),prior.size());wr32(coefficient,priorCoefficient);
}
#endif
} // namespace rt
