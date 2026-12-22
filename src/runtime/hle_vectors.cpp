// RL-NX: Stage 24. Native vector math and independent whole-array transforms.
#include "funcs.h"
#include "runtime.h"
#include "native_span.h"
#include "native_vectors.h"
#include "../../switch/src/native_jobs.h"
#include <atomic>

namespace rt {
void setPsq37(bool);void setPsq33(bool);bool psq37On();bool psq33On(); // RL-NX: diagnostic saves/restores settings.
namespace {
namespace nv=native_vectors;
namespace nf=native_fifo;
std::atomic<bool> s_vectors{false};
bool enabled(){return !RT_WATCHING()&&s_vectors.load(std::memory_order_relaxed);}
std::array<float,3> vector(const u8* p){return {bflt(ld32be(p)),bflt(ld32be(p+4)),bflt(ld32be(p+8))};}
// RL-NX (Stage109): Direct MEM1 arenaPtr reads for static DOL/SDA constants (avoids 5 rd32() calls per normalize).
inline float rdStaticFloat(u32 a){return bflt(ld32be(arenaPtr(a)));}
// RL-NX (Stage134): On non-oracle path, skip 3 redundant double Newton-Raphson iterations (~45 cycles)
// and 3 SDA ld32be reads; std::sqrt is already 53-bit IEEE-exact.
double length(const std::array<float,3>& v){
#if !defined(RL_NX_ORACLE)
    if (!g_oracleIo) [[likely]] {
        // RL-NX (Stage160): Single-precision dot + sqrtf on non-oracle builds (avoids double fcvt/fsqrt).
        const float sum = v[0]*v[0] + v[1]*v[1] + v[2]*v[2];
        return sum == 0.0f ? 0.0 : double(std::sqrt(sum));
    }
#else
    if (!g_oracleIo) [[likely]] {
        const double x=v[0], y=v[1], z=v[2];
        const double sum=std::fma(z,z,std::fma(y,y,x*x));
        return sum==0.0 ? 0.0 : std::sqrt(sum);
    }
#endif
    return nv::length(v,rdStaticFloat(0x8005cf28u),rdStaticFloat(0x8005cf2cu),rdStaticFloat(0x8005cf30u));
}
void lengthResult(Ctx& c,const std::array<float,3>& v,double size){c.r[3]=0x80060000u;c.f[1]=size;c.f[2]=c.ps1[2]=double(v[1]);}
void writeVector(u8* p,const std::array<float,3>& v){for(unsigned n=0;n<3;++n)st32be(p+4*n,fbits(v[n]));}
void note(unsigned count,bool parallel){
    if(g_oracleIo)return;static u64 batches=0,elements=0,jobs=0;++batches;elements+=count;jobs+=parallel;
    if(batches<=2||!(batches&(batches-1)))logf("native-vectors","batches=%llu vertices=%llu parallel=%llu",
        (unsigned long long)batches,(unsigned long long)elements,(unsigned long long)jobs);
}
// RL-NX (Stage131): Inline MEM1 + single-page VM fast path avoids out-of-line nativeSpan() on every vector op.
inline const u8* fastVecRead(u32 a, u32 n) {
    if (inArenaN(a, n)) [[likely]] return arenaPtr(a);
    const u32 o = a - kVmStart;
    if (o < kVmLen && (o & 0xFFFu) + n <= 0x1000u) [[likely]] {
        if (const u8* pg = g_vmRead[o >> 12]) [[likely]] return pg + (o & 0xFFFu);
    }
    return nativeSpan(a, n, false);
}
inline u8* fastVecWrite(u32 a, u32 n) {
    if (inArenaN(a, n)) [[likely]] return arenaPtr(a);
    const u32 o = a - kVmStart;
    if (o < kVmLen && (o & 0xFFFu) + n <= 0x1000u) [[likely]] {
        if (u8* pg = g_vmWrite[o >> 12]) [[likely]] return pg + (o & 0xFFFu);
    }
    return nativeSpan(a, n, true);
}
bool normalize(Ctx& c,bool separate){
    if(!enabled())return false;
    const u32 source=separate?c.r[4]:c.r[3],destination=c.r[3];
    u8* out=fastVecWrite(destination,12); if(!out)return false; const u8* in=(source==destination)?out:fastVecRead(source,12);
    if(!in||!out||(in!=out&&nativeOverlap(in,12,out,12)))return false;
    const auto v=vector(in);const double size=length(v);const float rounded=float(size);
    // RL-NX (Stage134): Cache immutable DOL/SDA epsilon & unit constants on non-oracle path.
    float epsilon, unit;
    if (!g_oracleIo) [[likely]] {
        static const float s_eps = rdStaticFloat(0x80098cfcu);
        static const float s_unit = rdStaticFloat(0x80098cd0u);
        epsilon = s_eps;
        unit = s_unit;
    } else {
        epsilon = rdStaticFloat(0x80098cfcu); // RL-NX: r2-5D24, the original threshold.
        unit = rdStaticFloat(0x80098cd0u);
    }
    float f2=v[1];u32 r3=0x80060000u;
    if(rounded>epsilon){f2=float(unit/rounded);std::array<float,3> result;for(unsigned n=0;n<3;++n)result[n]=float(v[n]*f2);writeVector(out,result);}
    else if(separate&&in!=out){r3=ld32be(in);std::memcpy(out,in,12);}
    const u32 lrAddr=c.r[1]+4u;if(inArenaN(lrAddr,4u))[[likely]]st32be(arenaPtr(lrAddr),c.lr);else wr32(lrAddr,c.lr);lengthResult(c,v,size);c.r[3]=r3;c.f[2]=c.ps1[2]=double(f2);return true;
}
} // namespace
void setNativeVectors(bool on){s_vectors.store(on,std::memory_order_relaxed);logf("native-vectors","NATIVE VECTORS %s (R2_NATIVE_VECTORS / - menu NATIVE VECTORS)",on?"on":"off");}
bool nativeVectorsOn(){return s_vectors.load(std::memory_order_relaxed);}
#if defined(RL_NX_ORACLE)
#define RL_VECTOR_PROBE(pc) oracleProbe(pc,c) // RL-NX: probe the native wrapper, including its array output.
#else
#define RL_VECTOR_PROBE(pc) ((void)0)
#endif
void hle_VectorLengthNative(Ctx& c){RL_VECTOR_PROBE(0x7fc90a9cu);if(enabled())if(const u8* p=fastVecRead(c.r[3],12)){const auto v=vector(p);lengthResult(c,v,length(v));return;}f_7FC90A9C_orig(c);}
void hle_VectorNormalizeNative(Ctx& c){RL_VECTOR_PROBE(0x7fc90d50u);if(normalize(c,false))return;f_7FC90D50_orig(c);}
void hle_VectorNormalizeOutNative(Ctx& c){RL_VECTOR_PROBE(0x7fc90de4u);if(normalize(c,true))return;f_7FC90DE4_orig(c);}
void hle_VectorDistanceNative(Ctx& c){
    RL_VECTOR_PROBE(0x7fc90b08u);
    if(enabled()) {const u8* a=fastVecRead(c.r[3],12);const u8* b=fastVecRead(c.r[4],12);if(a&&b){
        auto v=vector(a);const auto other=vector(b);for(unsigned i=0;i<3;++i)v[i]=float(v[i]-other[i]);
        const auto size=length(v);const u32 lrAddr=c.r[1]+4u;if(inArenaN(lrAddr,4u))[[likely]]st32be(arenaPtr(lrAddr),c.lr);else wr32(lrAddr,c.lr);lengthResult(c,v,size);c.ps1[1]=double(v[2]);return;
    }}f_7FC90B08_orig(c);
}
void hle_VectorNormalizeFastNative(Ctx& c){
    RL_VECTOR_PROBE(0x7fc90db8u);
    if(enabled()&&!c.gqr[0]){const u8* in=fastVecRead(c.r[4],12);u8* out=fastVecWrite(c.r[3],12);if(in&&out){
        const auto v=vector(in);const float xx=float(v[0]*v[0]),yy=float(v[1]*v[1]);
        const double zz=std::fma(double(v[2]),double(v[2]),double(xx));
        const float sum=float(zz+double(yy));
        // RL-NX: Keep NaN payloads, infinities and a zero/underflowed norm in the original paired-single path.
        if(!(sum>0.0f) || !std::isfinite(sum)) {f_7FC90DB8_orig(c);return;}
        const double inv=1.0/std::sqrt(double(sum));
        std::array<float,3> result;for(unsigned i=0;i<3;++i)result[i]=float(double(v[i])*inv);writeVector(out,result);
        c.f[1]=c.ps1[1]=double(result[2]);c.f[2]=inv;c.ps1[2]=c.ps1[3];return;
    }}f_7FC90DB8_orig(c);
}
void hle_ObjectVertexBatch(Ctx& c){
    RL_VECTOR_PROBE(0x7fc27e10u);
    // RL-NX: Native MTX preserves different FP temporaries than the guest callees used by this fused batch.
    // Keep their existing ABI through the original object routine until that combination is specialized too.
    if(enabled()&&!nativeMtxOn()&&!c.gqr[0])if(u8* object=nativeSpan(c.r[3],0x194,false)) {
        const u32 count=ld32be(object+0x10),base=ld32be(object+0x1c),clearBase=ld32be(object+0x28),clearCount=ld32be(object+0x2c);
        if(count>=3&&count<=4096&&clearCount<=4096) {
            u8* vertices=nativeSpan(base,count*12,true);u8* external=nativeSpan(c.r[4],48,false);
            u8* cleared=clearCount?nativeSpan(clearBase,clearCount*12,true):nullptr;
            if(vertices&&external&&(!clearCount||cleared)&&!nativeOverlap(vertices,count*12,object,0x194)&&
               !nativeOverlap(vertices,count*12,external,48)&&(!clearCount||!nativeOverlap(vertices,count*12,cleared,clearCount*12))) {
                nv::TransformBatch batch{};batch.vectors=vertices;
                batch.first=nv::inverse(nv::objectMatrix(object+0x150),bflt(rd32(0x80098cd0u)));
                for(unsigned i=0;i<12;++i)batch.second[i]=bflt(ld32be(external+4*i));
                bool finite=true;for(float value:batch.first)finite&=std::isfinite(value);
                if(finite) {
                    wr32(c.r[1]+4,c.lr);bool parallel=false;
#if defined(__SWITCH__)
                    if(!g_oracleIo)parallel=rlnxNativeArray(nv::transformRange,&batch,count,64);
#endif
                    if(!parallel)nv::transformRange(&batch,0,count);
                    if(clearCount)std::memset(cleared,0,clearCount*12);
                    c.r[3]=clearBase;c.r[4]=0;
                    c.f[1]=double(batch.second[2]);c.ps1[1]=double(batch.second[3]);
                    c.f[2]=double(batch.second[4]);c.ps1[2]=double(batch.second[5]);note(count,parallel);return;
                }
            }
        }
    }
    f_7FC27E10_orig(c);
}
#if defined(RL_NX_ORACLE)
// RL-NX: Explicit synthetic inputs stay in unused arena slack, outside MEM1 and the dead-stack hash exclusion.
// This diagnostic calls the interpreter/native oracle; it never executes guest code on a worker.
void nativeVectorOracleFrame(u64 frame) {
    static bool done=false;
    static const bool requested=envFlag("R2_ORACLE_NATIVE");
    if(done||!requested||frame<360)return;
    done=true;
    constexpr u32 base=0x8f000000u,bytes=0x22000u;
    static std::array<u8,bytes> previous;
    u8* const memory=arenaPtr(base);
    std::memcpy(previous.data(),memory,bytes);std::memset(memory,0,bytes);
    auto real=[](u32 address,float value){wr32(address,fbits(value));};
    const u32 vectorIn=base+0x1000,other=base+0x1100,output=base+0x1200;
    for(unsigned i=0;i<3;++i){real(vectorIn+i*4,float(i+1)*3.25f);real(other+i*4,float(i)-2.5f);}
    const Ctx saved=curCtx();
    extern void hotLightOracleFrame(const Ctx&); // RL-NX: Stage 41.
    hotLightOracleFrame(saved);
    extern void hotCollisionOracleFrame(const Ctx&); // RL-NX: Stage 42.
    hotCollisionOracleFrame(saved);
    extern void hotCullingOracleFrame(const Ctx&); // RL-NX: Stage 43.
    hotCullingOracleFrame(saved);
    extern void hotObjectsOracleFrame(const Ctx&); // RL-NX: Stage 45.
    hotObjectsOracleFrame(saved);
    extern void hotDrawingOracleFrame(const Ctx&); extern void hotSlabOracleFrame(const Ctx&); // RL-NX: Stage 46.
    hotDrawingOracleFrame(saved);hotSlabOracleFrame(saved);
    extern void hotRanksOracleFrame(const Ctx&); // RL-NX: Stage 48.
    hotRanksOracleFrame(saved);
    for(u32 pc:{0x7fc90a9cu,0x7fc90d50u,0x7fc90de4u,0x7fc90b08u,0x7fc90db8u,0x7fc27e10u}) {
        Ctx fixture=saved;fixture.r[1]=base+0x20000;fixture.r[3]=vectorIn;fixture.r[4]=other;
        fixture.lr=0x7fc12340;fixture.gqr[0]=0;
        if(pc==0x7fc90de4u||pc==0x7fc90db8u){fixture.r[3]=output;fixture.r[4]=vectorIn;}
        if(pc==0x7fc27e10u) {
            const u32 object=base+0x2000,matrix=base+0x3000,vertices=base+0x4000,clear=base+0x6000;
            fixture.r[3]=object;fixture.r[4]=matrix;
            wr32(object+0x10,256);wr32(object+0x1c,vertices);wr32(object+0x28,clear);wr32(object+0x2c,256);
            for(unsigned i=0;i<9;++i)real(object+0x150+4*i,i%4==0?1.0f:0.0f);
            real(object+0x174,2.0f);real(object+0x178,-1.0f);real(object+0x17c,3.0f);real(object+0x190,1.25f);
            const float transform[12]={1,0,0,10,0,1,0,20,0,0,1,-4};
            for(unsigned i=0;i<12;++i)real(matrix+4*i,transform[i]);
            for(unsigned i=0;i<256*3;++i){real(vertices+4*i,float(i%31)*.125f);wr32(clear+4*i,0xcccccccc);}
        }
        logf("native-oracle","synthetic resident-input fixture %08X",pc);
        oracleProbe(pc,fixture);
    }
    // RL-NX: Stage 27 quantized terrain loop, with synthetic caller records and real interpreter comparison.
    for(unsigned variant=0;variant<4;++variant) {
        Ctx fixture=saved;fixture.r[1]=base+0x20000;fixture.r[3]=23;fixture.r[4]=9;
        fixture.r[5]=variant?24:2;fixture.r[6]=13;fixture.r[7]=29;
        fixture.r[8]=variant&1?0x8000000u:0x1000000u;fixture.r[9]=100;fixture.r[10]=2;
        fixture.gqr[1]=0x00040004;fixture.gqr[5]=0x00040004;fixture.gqr[6]=0x10050707;fixture.gqr[7]=0x00060006;
        if(variant==3)fixture.gqr[7]=0x01060006; // RL-NX: changed formats retain the original path.
        for(unsigned i=0;i<4;++i) {
            const u32 rec=base+0x7000+i*0x100,buffer=base+0x8000+i*0x1000;
            wr32(fixture.r[1]+8+i*4,rec);wr32(rec,buffer);wr32(rec+4,buffer+512);wr32(rec+8,buffer);wr32(rec+12,40);
            for(unsigned n=0;n<1024;++n)memory[buffer-base+n]=u8(n*37+i*13);
        }
        logf("qps-oracle","7FCC3494 synthetic variant %u",variant);
        oracleProbe(0x7fcc3494u,fixture);
    }
    // RL-NX: Stage 39 real interpreter comparisons for both new generated loops, including independent OFF paths.
    const bool prior37=psq37On(),prior33=psq33On();
    for(u32 pc:{0x7fcc37dcu,0x7fcc33c4u})for(unsigned variant=0;variant<8;++variant) {
        Ctx fixture=saved;fixture.r[1]=base+0x20000;fixture.r[3]=23;fixture.r[4]=9;
        fixture.r[5]=variant?24:2;fixture.r[6]=13;fixture.r[7]=29;
        fixture.r[8]=variant==0?0:variant==2?0x08000000u:variant==3?0x10000000u:variant==4?0xffffffffu:0x01000000u;
        fixture.r[9]=100;fixture.r[10]=2;fixture.lr=0x7fc12340;
        constexpr u32 formats[]={0,0x08070804u,0x07070807u,0x01040104u,0x01060106u,0x00040004u,0x10050707u,0x00060006u};
        for(unsigned i=1;i<8;++i)fixture.gqr[i]=formats[i];
        if(variant==5)fixture.gqr[4]=0x02060006u;
        if(variant==6)fixture.gqr[7]=0x01060006u;
        setPsq37(pc==0x7fcc37dcu&&variant!=7);setPsq33(pc==0x7fcc33c4u&&variant!=7);
        for(unsigned i=0;i<4;++i) {
            const u32 rec=base+0x7000+i*0x100,buffer=base+0x8000+i*0x1000;
            wr32(fixture.r[1]+8+i*4,rec);
            for(unsigned n=0;n<4096;++n)memory[buffer-base+n]=u8(n*37+i*13);
            if(i==1) {wr32(rec,16);wr32(rec+4,16);wr32(rec+8,16);wr32(rec+12,16);}
            else if(i==2) {wr32(rec,3);wr32(rec+4,3);wr32(rec+8,5);wr32(rec+12,7);}
            else {wr32(rec,buffer+512);wr32(rec+4,buffer+512);wr32(rec+8,buffer+512);wr32(rec+12,buffer+512);}
        }
        logf("qps-oracle","%08X synthetic variant %u entry=%s",pc,variant,
             (pc==0x7fcc37dcu?psqLoop37Enter(fixture):psqLoop33Enter(fixture))?"specialized":"fallback");
        oracleProbe(pc,fixture);
    }
    setPsq37(prior37);setPsq33(prior33);
    std::memcpy(memory,previous.data(),bytes);
}
#endif
#undef RL_VECTOR_PROBE
} // namespace rt
