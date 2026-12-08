// RL-NX: Stage 30. Native common within-row terrain advance; callbacks remain on the guest thread.
#include "funcs.h"
#include "runtime.h"
#include "native_span.h"
#include "native_terrain.h"
#include <atomic>
namespace {
std::atomic<bool> enabled{false};
std::atomic<uint64_t> nativeCalls{0},fallbackCalls{0};
}
extern "C" void rlnxNativeTerrainSet(int on){enabled.store(on!=0,std::memory_order_relaxed);rt::logf("native-terrain","NATIVE TERRAIN %s (R2_NATIVE_TERRAIN / - menu NATIVE TERRAIN)",on?"on":"off");}
extern "C" int rlnxNativeTerrainOn(){return enabled.load(std::memory_order_relaxed);}
extern "C" void rlnxNativeTerrainTotals(uint64_t* calls,uint64_t* fallback){*calls=nativeCalls.load(std::memory_order_relaxed);*fallback=fallbackCalls.load(std::memory_order_relaxed);}
namespace rt {
namespace {
bool commonAdvance(Ctx& c,bool inspect=false){ // RL-NX: pure eligibility check for targeted oracle selection.
 // RL-NX: All rejection occurs before guest writes. Do not suppress pending safepoints or watch/trace hooks.
 if(g_trace||RT_WATCHING()||(g_irqPending&&!g_oracleIo)||c.gqr[0])return false;
 constexpr u32 terrain=0x7fdf5a90u;
 u8* state=nativeSpan(terrain,0x298,true);if(!state)return false;
 const u32 left=ld32be(state+0x240),right=ld32be(state+0x244);
 if(left<1||left>5||right<1||right>5)return false;
 if(c.r[1]<0x50||c.r[1]+8<c.r[1])return false;
 const u32 frame=c.r[1]-0x50;
 if(frame-0x80000000u>=kGuestRamSize)return false; // RL-NX: S accessors require the cached arena, never VM/locked cache.
 // RL-NX: Check both translations before using an operand for read-modify-write.
 const u32 addresses[]={c.r[3],c.r[4],c.r[5],c.r[6],c.r[7],frame};
 const u32 sizes[]={4,4,4,4,12,0x58};u8* spans[6]{};
 for(unsigned i=0;i<6;++i){
  spans[i]=nativeSpan(addresses[i],sizes[i],i!=1);if(!spans[i]||nativeSpan(addresses[i],sizes[i],false)!=spans[i])return false;
  if(nativeOverlap(spans[i],sizes[i],state,0x298))return false;
  for(unsigned j=0;j<i;++j)if(nativeOverlap(spans[i],sizes[i],spans[j],sizes[j]))return false;
 }
 if(nativeSpan(terrain,0x298,false)!=state)return false;
 const u32 column=ld32be(spans[0])+ld32be(state+0x130);
 if(column==ld32be(state+0x134))return false; // RL-NX: Row changes/shared traversal workspace keep the original.
 native_terrain::Planes planes;if(!native_terrain::advance(state,left,right,planes))return false;
 const u8* bias=nativeSpan(0x800990f8u,8,false);const u8* zero=nativeSpan(0x800990f0u,4,false);
 if(!bias||!zero)return false;
 // RL-NX: Earlier guest stores must not change constants subsequently consumed by this common path.
 if(nativeOverlap(state,0x298,bias,8)||nativeOverlap(state,0x298,zero,4))return false;
 for(unsigned i=0;i<6;++i)if(i!=1&&(nativeOverlap(spans[i],sizes[i],bias,8)||nativeOverlap(spans[i],sizes[i],zero,4)))return false;
 const double integerBias=bdbl((u64(ld32be(bias))<<32)|ld32be(bias+4));
 if(!std::isfinite(integerBias)||(g_irqPending&&!g_oracleIo))return false;
 const u32 row=ld32be(spans[1]);
 const float x=float(bdbl(0x4330000000000000ull|u64(column^0x80000000u))-integerBias);
 const float z=float(bdbl(0x4330000000000000ull|u64(row^0x80000000u))-integerBias);
 if(inspect)return true; // RL-NX: no architectural/memory writes during oracle candidate selection.
 // RL-NX: Commit the original frame bytes, scalar outputs and whole five-element result array.
 u8* stack=spans[5];const u32 savedLr=c.lr,oldSp=c.r[1];
 st32be(stack+0x54,savedLr);st32be(stack,oldSp);
 for(unsigned i=0;i<7;++i)st32be(stack+0x34+4*i,c.r[25+i]);
 st32be(stack+0x20,0x43300000);st32be(stack+0x24,column^0x80000000u);
 st32be(stack+0x28,0x43300000);st32be(stack+0x2c,row^0x80000000u);
 for(unsigned i=0;i<5;++i)st32be(state+0x25c+4*i,fbits(planes.values[i]));
 st32be(spans[2],fbits(planes.firstBound));st32be(spans[3],fbits(planes.lastBound));st32be(spans[0],column);
 st32be(spans[4],fbits(x));st32be(spans[4]+4,d2s(s2d(ld32be(zero))));st32be(spans[4]+8,fbits(z));
 c.r[1]=frame;c.r[3]=addresses[4];c.r[4]=terrain+0x210;c.r[5]=addresses[4];c.ca=right<=4;
 c.lr=0x7fcbaea8u;
 // RL-NX: Keep the existing matrix hook and its option-dependent volatile-register behavior.
 // Its resident straight-line body has no callbacks, allocation, FIFO stores or safepoints.
 f_7FC8F9F0(c);
 c.f[1]=s2d(d2s(c.f[1]));c.ps1[1]=s2d(d2s(c.ps1[1]));
 c.r[1]=oldSp;c.r[3]=1;c.r[4]=terrain+0x210;c.lr=savedLr;
 return true;
}
}
#if defined(RL_NX_ORACLE)
// RL-NX: The oracle mutes device delivery; a pending host event cannot invalidate its private arithmetic pass.
bool nativeTerrainOracleEligible(Ctx& c){return enabled.load(std::memory_order_relaxed)&&commonAdvance(c,true);}
#endif
bool tryNativeTerrainAdvance(Ctx& c){
 if(!enabled.load(std::memory_order_relaxed))return false;
 const bool result=commonAdvance(c);
 if(g_oracleIo){if(result)logf("terrain-oracle","7FCBAD28 native common step exercised");}
 else {auto& counter=result?nativeCalls:fallbackCalls;counter.store(counter.load(std::memory_order_relaxed)+1,std::memory_order_relaxed);}
 return result;
}
} // namespace rt
