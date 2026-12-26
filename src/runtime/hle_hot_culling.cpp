// RL-NX: Stage 43. Resident culling, with original fallbacks and per-function counters.
#ifdef __SWITCH__
#include "../../switch/deko/stage136.h"
#include "../../switch/deko/stage145.h"
#include "../../switch/src/native_jobs.h"
#endif
#include "funcs.h"
#include "runtime.h"
#include "native_span.h"
#include "hw/gx_fifo.h"
#include "../../extern/aurora/lib/gx/tile_packet.hpp" // RL-NX (Stage173)
#include <array>
#include <atomic>
#include <cmath> // RL-NX: Stage 43 finite guards and absolute projections.
#if defined(__aarch64__) || defined(RL_NX_PCTEST)
#include <arm_neon.h>
#include "terrain_vertex.h" // RL-NX (Stage173)
#endif
namespace rt {
extern std::atomic<bool> g_hotMaster;
bool hotMasterOn();bool hotFunctionDisabled(u32);
namespace {
std::atomic<bool> groupOn{true};
// RL-NX: Stage 43. Plane tests keep the PPC operation order and the live PS1
// halves of restored nonvolatile FPRs. Dead leaf frames can be omitted only
// when they do not alias any operand.
// RL-NX (Stage110): NEON 4-wide big-endian exponent mask check (48 floats in 12 vector ops vs 48 scalar branches).
inline bool finiteWords(const u8* p,unsigned count) {
    unsigned i=0;
#if defined(__aarch64__) || defined(RL_NX_PC_NEON)
    const uint32x4_t expMask = vdupq_n_u32(0x7F800000u);
    uint32x4_t bad = vdupq_n_u32(0u);
    for(; i + 4 <= count; i += 4) {
        const uint8x16_t raw = vld1q_u8(p + 4 * i);
        const uint32x4_t be = vreinterpretq_u32_u8(vrev32q_u8(raw));
        bad = vorrq_u32(bad, vceqq_u32(vandq_u32(be, expMask), expMask));
    }
    if (vmaxvq_u32(bad)) [[unlikely]] return false;
#endif
    for(; i < count; ++i)
        if ((ld32be(p + 4 * i) & 0x7F800000u) == 0x7F800000u) [[unlikely]] return false;
    return true;
}
// RL-NX (Stage130): Inline MEM1 fast-path wrapper over nativeSpan to avoid out-of-line calls on every cull.
__attribute__((always_inline)) inline const u8* fastCullRead(u32 a, u32 n) {
    if (inArenaN(a, n)) [[likely]] return arenaPtr(a);
    return nativeSpan(a, n, false);
}
__attribute__((always_inline)) inline u8* fastCullWrite(u32 a, u32 n) {
    if (inArenaN(a, n)) [[likely]] return arenaPtr(a);
    return nativeSpan(a, n, true);
}
bool sphereCull(Ctx& c) {
    if(c.r[1]<0x80000000u+48 || c.r[1]>=0x90000000u)return false; // RL-NX: cached guest stack only.
    if(g_trace || RT_WATCHING() || c.gqr[0] || (g_irqPending && !g_oracleIo) || !std::isfinite(c.f[1])) return false;
    const u8* view=fastCullRead(c.r[3],104);
    const u8* point=fastCullRead(c.r[4],12);
    u8* frame=fastCullWrite(c.r[1]-48,48);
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
    const u8* view=fastCullRead(c.r[3],112);
    const u8* point=fastCullRead(c.r[4],12);
    const u8* edges=fastCullRead(c.r[5],36);
    u8* frame=fastCullWrite(c.r[1]-72,72);
    if(!view || !point || !edges || !frame || nativeOverlap(frame,72,view,112) ||
       nativeOverlap(frame,72,point,12) || nativeOverlap(frame,72,edges,36) ||
       !finiteWords(view+32,20) || !finiteWords(point,3) || !finiteWords(edges,9)) return false;
    const float x=bflt(ld32be(point)),y=bflt(ld32be(point+4)),z=bflt(ld32be(point+8));
    // RL-NX (Stage109): Avoid 2 KiB full-Ctx copy per boxCull call; commit modified fields only on completion.
    double ps1_14=s2d(d2s(c.ps1[14])),ps1_15=s2d(d2s(c.ps1[15]));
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
            ps1_14=s2d(fbits(d));ps1_15=s2d(fbits(d-radius));
            if(center<d-radius) {accepted=false;++planeIndex;break;}
        }
    }
    c.f[1]=s2d(fbits(z));c.ps1[1]=1.0;
    c.ps1[14]=ps1_14;c.ps1[15]=ps1_15;
    for(unsigned i=0;i<3;++i) {c.ps1[16+2*i]=s2d(ld32be(edges+12*i+4));c.ps1[17+2*i]=1.0;}
    c.f[2]=s2d(ld32be(view+32+16*planeIndex));
    c.ps1[2]=s2d(ld32be(view+36+16*planeIndex));
    c.r[3]=accepted;
    return true;
}

// RL-NX: Stage 43. Transform the sphere/OBB once, then call the same native
// leaf tests. Any unsupported arithmetic or operand alias rejects before writes.
bool objectCull(Ctx& c) {
    if(g_trace || RT_WATCHING() || c.gqr[0] || (g_irqPending && !g_oracleIo)) return false;
    const u32 sp=c.r[1],viewAddress=c.r[3];
    const u8* object=fastCullRead(c.r[4]+32,4);
    if(!object || sp<0x800000d0u || sp>=0x90000000u) return false;
    const u32 boundsAddress=ld32be(object);
    u8* frame=nullptr;
    if(!boundsAddress) {
        frame=fastCullWrite(sp-208,216);
        if(!frame || nativeOverlap(frame,216,object,4)) return false;
        st32be(frame+212,c.lr);c.r[3]=1;
        c.f[1]=s2d(d2s(c.f[1]));c.ps1[1]=s2d(d2s(c.ps1[1]));
        for(unsigned i:{27u,29u,30u,31u})c.ps1[i]=s2d(d2s(c.ps1[i]));
        return true;
    }
    const u8* bounds=fastCullRead(boundsAddress,64);
    const u8* matrix=fastCullRead(c.r[5],48);
    const u8* view=fastCullRead(viewAddress,112);
    const u8* coefficient=arenaPtr(0x8009aaD8u); // RL-NX (Stage110): static SDA constant in MEM1 (r2-16200).
    // RL-NX (Stage131): Skip frame resolution + 5x nativeOverlap on non-oracle path (never writes frame),
    // and defer OBB finiteWords(bounds+16, 12) until sphereAccepted.
    if(!bounds || !matrix || !view || !coefficient ||
       !finiteWords(bounds,4) || !finiteWords(matrix,12) || !finiteWords(view+32,20)) return false;
    if(g_oracleIo) {
        frame=fastCullWrite(sp-208,216);
        if(!frame || nativeOverlap(frame,216,object,4) ||
           nativeOverlap(frame,216,bounds,64) || nativeOverlap(frame,216,matrix,48) ||
           nativeOverlap(frame,216,view,112) || nativeOverlap(frame,216,coefficient,4) ||
           !finiteWords(bounds+16,12)) return false;
    }
    std::array<std::array<float,3>,5> vectors;
    constexpr unsigned offsets[]={0,16,28,40,52};
#if defined(__aarch64__) || defined(RL_NX_PC_NEON)
    // RL-NX (Stage130): Transform sphere center (i=0) first; only transform OBB center+axes (i=1..4) if sphere is accepted (non-oracle).
    // Stage137: transpose three big-endian model rows in registers. Retain
    // original paired-single arithmetic and all exceptional-input fallbacks.
    const auto row137 = [](const u8* p) { return vreinterpretq_f32_u8(vrev32q_u8(vld1q_u8(p))); };
    const auto a137 = vtrnq_f32(row137(matrix),row137(matrix+16));
    const auto b137 = vtrnq_f32(row137(matrix+32),vdupq_n_f32(0.f));
    const auto cx=vcombine_f32(vget_low_f32(a137.val[0]),vget_low_f32(b137.val[0]));
    const auto cy=vcombine_f32(vget_low_f32(a137.val[1]),vget_low_f32(b137.val[1]));
    const auto cz=vcombine_f32(vget_high_f32(a137.val[0]),vget_high_f32(b137.val[0]));
    const auto ct=vcombine_f32(vget_high_f32(a137.val[1]),vget_high_f32(b137.val[1]));
    auto xformVec = [&](unsigned i) __attribute__((always_inline)) -> bool {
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
        return true;
    };
    if(!xformVec(0)) return false;
#else
    auto xformVec = [&](unsigned i) -> bool {
        for(unsigned row=0;row<3;++row) {
            const float x=bflt(ld32be(bounds+offsets[i])),y=bflt(ld32be(bounds+offsets[i]+4));
            const float z=bflt(ld32be(bounds+offsets[i]+8));
            const u8* m=matrix+16*row;
            const float lane0=fmaF(z,bflt(ld32be(m+8)),x*bflt(ld32be(m)));
            const float lane1=i<2?fmaF(1.0f,bflt(ld32be(m+12)),y*bflt(ld32be(m+4))):
                fmaF(z,0.0f,y*bflt(ld32be(m+4)));
            vectors[i][row]=lane0+lane1;
            if(!std::isfinite(vectors[i][row])) return false;
        }
        return true;
    };
    if(!xformVec(0)) return false;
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
    // RL-NX (Stage130): Direct inline sphere+OBB frustum test on non-oracle path eliminates 7 redundant nativeSpan calls,
    // 47 redundant finiteWords checks, dead stack saves/reloads, and OBB transform on sphere-culled objects.
    if (!g_oracleIo) [[likely]] {
        const float sx=vectors[0][0], sy=vectors[0][1], sz=vectors[0][2];
        c.f[2]=s2d(fbits(sz)); c.ps1[2]=1.0;
        for(unsigned i=14;i<=18;++i) c.ps1[i]=s2d(d2s(c.ps1[i]));
        // RL-NX (Stage134): Load the 4 frustum planes once (NEON byte-swap on AArch64) and reuse for sphere + OBB tests.
        alignas(16) float pl[4][4];
#if defined(__aarch64__) || defined(RL_NX_PC_NEON)
        for(unsigned i=0;i<4;++i) {
            const uint8x16_t raw = vld1q_u8(view + 32 + 16*i);
            vst1q_f32(pl[i], vreinterpretq_f32_u8(vrev32q_u8(raw)));
        }
#else
        for(unsigned i=0;i<4;++i) {
            const u8* plane=view+32+16*i;
            pl[i][0]=bflt(ld32be(plane)); pl[i][1]=bflt(ld32be(plane+4));
            pl[i][2]=bflt(ld32be(plane+8)); pl[i][3]=bflt(ld32be(plane+12));
        }
#endif
        const float nearZ = bflt(ld32be(view+100));
        bool sphereAccepted=!(sz<nearZ);
        if(sphereAccepted) {
            bool outside[4];
#if defined(__SWITCH__) && (defined(__aarch64__) || defined(RL_NX_PCTEST))
            if(s136::on(s136::Stage138)) {
                // Preserve the two additions and separate multiplications (-ffp-contract=off).
                const auto planes=vld4q_f32(&pl[0][0]);
                const auto xy=vaddq_f32(vmulq_n_f32(planes.val[0],sx),vmulq_n_f32(planes.val[1],sy));
                const auto dist=vaddq_f32(xy,vmulq_n_f32(planes.val[2],sz));
                const auto edge=vsubq_f32(planes.val[3],vdupq_n_f32(sphereRadius));
                outside[0]=vmaxvq_u32(vcltq_f32(dist,edge))!=0;
                outside[1]=outside[2]=outside[3]=false;
                s136::note138(s136::Cull);
            } else
#endif
            for(unsigned i=0;i<4;++i) {
                const float xy=pl[i][0]*sx+pl[i][1]*sy;
                const float value=xy+pl[i][2]*sz;
                const float boundary=pl[i][3]-sphereRadius;
                outside[i]=value<boundary;
            }
            c.ps1[14]=s2d(fbits(pl[1][3]-sphereRadius));
            c.ps1[15]=s2d(fbits(pl[2][3]));
            c.ps1[16]=s2d(fbits(pl[2][3]-sphereRadius));
            c.ps1[17]=s2d(fbits(pl[3][3]));
            c.ps1[18]=s2d(fbits(pl[3][3]-sphereRadius));
            sphereAccepted=!(outside[0]||outside[1]||outside[2]||outside[3]);
        }
        if(sphereAccepted) {
            if(!finiteWords(bounds+16,12) || !xformVec(1) || !xformVec(2) || !xformVec(3) || !xformVec(4)) return false;
            const float bx=vectors[1][0], by=vectors[1][1], bz=vectors[1][2];
            double ps1_14=s2d(d2s(c.ps1[14])), ps1_15=s2d(d2s(c.ps1[15]));
            bool boxAccepted=!(bz<nearZ);
            unsigned planeIndex=0;
            if(boxAccepted) {
#if defined(__SWITCH__) && (defined(__aarch64__) || defined(RL_NX_PCTEST))
                // RL-NX (Stage163): NEON 4-plane OBB test in parallel (preserves exact planeIndex/ps1 on reject).
                const auto planes = vld4q_f32(&pl[0][0]);
                const auto pa = planes.val[0], pb = planes.val[1], pc = planes.val[2], pd = planes.val[3];
                const auto p0 = vabsq_f32(vaddq_f32(vaddq_f32(vmulq_n_f32(pa, vectors[2][0]), vmulq_n_f32(pb, vectors[2][1])), vmulq_n_f32(pc, vectors[2][2])));
                const auto p1 = vabsq_f32(vaddq_f32(vaddq_f32(vmulq_n_f32(pa, vectors[3][0]), vmulq_n_f32(pb, vectors[3][1])), vmulq_n_f32(pc, vectors[3][2])));
                const auto p2 = vabsq_f32(vaddq_f32(vaddq_f32(vmulq_n_f32(pa, vectors[4][0]), vmulq_n_f32(pb, vectors[4][1])), vmulq_n_f32(pc, vectors[4][2])));
                const auto rad = vaddq_f32(vaddq_f32(p0, p1), p2);
                const auto ctr = vaddq_f32(vaddq_f32(vmulq_n_f32(pa, bx), vmulq_n_f32(pb, by)), vmulq_n_f32(pc, bz));
                const auto bound = vsubq_f32(pd, rad);
                const auto fail = vcltq_f32(ctr, bound);
                if (vmaxvq_u32(fail) == 0u) [[likely]] {
                    planeIndex = 4u;
                    ps1_14 = s2d(fbits(pl[3][3]));
                    ps1_15 = s2d(fbits(vgetq_lane_f32(bound, 3)));
                } else {
                    alignas(16) u32 fArr[4];
                    alignas(16) float bArr[4];
                    vst1q_u32(fArr, fail);
                    vst1q_f32(bArr, bound);
                    for (; planeIndex < 4; ++planeIndex) {
                        ps1_14 = s2d(fbits(pl[planeIndex][3]));
                        ps1_15 = s2d(fbits(bArr[planeIndex]));
                        if (fArr[planeIndex]) { boxAccepted = false; ++planeIndex; break; }
                    }
                }
#else
                for(;planeIndex<4;++planeIndex) {
                    const float a=pl[planeIndex][0], b=pl[planeIndex][1];
                    const float az=pl[planeIndex][2], d=pl[planeIndex][3];
                    const float p0=std::fabs((a*vectors[2][0]+b*vectors[2][1])+az*vectors[2][2]);
                    const float p1=std::fabs((a*vectors[3][0]+b*vectors[3][1])+az*vectors[3][2]);
                    const float p2=std::fabs((a*vectors[4][0]+b*vectors[4][1])+az*vectors[4][2]);
                    const float rad=(p0+p1)+p2;
                    const float center=(a*bx+b*by)+az*bz;
                    ps1_14=s2d(fbits(d)); ps1_15=s2d(fbits(d-rad));
                    if(center<d-rad) { boxAccepted=false; ++planeIndex; break; }
                }
#endif
            }
            c.f[1]=s2d(fbits(bz)); c.ps1[1]=1.0;
            c.ps1[14]=ps1_14; c.ps1[15]=ps1_15;
            for(unsigned i=0;i<3;++i) { c.ps1[16+2*i]=s2d(fbits(vectors[2+i][1])); c.ps1[17+2*i]=1.0; }
            c.f[2]=s2d(ld32be(view+32+16*planeIndex));
            c.ps1[2]=s2d(ld32be(view+36+16*planeIndex));
            c.r[3]=boxAccepted;
        } else {
            c.f[1]=s2d(fbits(sphereRadius));
            c.ps1[1]=s2d(fbits(sphereRadius));
            c.r[3]=0;
        }
        c.ps1[27]=s2d(fbits(rz)); c.ps1[28]=transformedRadius; c.ps1[29]=s2d(fbits(ry));
        c.ps1[30]=s2d(fbits(matrixY)); c.ps1[31]=s2d(fbits(scale));
        return true;
    }
    if(!xformVec(1) || !xformVec(2) || !xformVec(3) || !xformVec(4)) return false;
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
    bool disabled=false;u64 calls=0,fallbacks=0;
};
Entry entries[]={
{0x7fd2900cu,sphereCull,f_7FD2900C_orig},
{0x7fd29220u,boxCull,f_7FD29220_orig},
{0x7fd2934cu,objectCull,f_7FD2934C_orig}
};
inline bool enabled(const Entry& entry){return g_hotMaster.load(std::memory_order_relaxed) && groupOn.load(std::memory_order_relaxed) && !entry.disabled;}
void note(const char* phase,const Entry& entry){
    logf("hot-native","%s %08X enabled=%d calls=%llu fallback=%llu",phase,entry.address,enabled(entry),
         (unsigned long long)entry.calls,(unsigned long long)entry.fallbacks);
}
template<bool (*Native)(Ctx&), void (*Orig)(Ctx&)>
__attribute__((always_inline)) inline void runDirect(Entry& entry, Ctx& c) {
#if defined(RL_NX_ORACLE)
    oracleProbe(entry.address,c);
#endif
    if(enabled(entry) && Native(c)) [[likely]] {
#if defined(RL_NX_ORACLE)
        if(g_oracleIo) [[unlikely]] { logf("hot-oracle","%08X ran native",entry.address); return; }
#endif
        if(++entry.calls == 1u) [[unlikely]] note("first native",entry);
        return;
    }
#if defined(RL_NX_ORACLE)
    if(!g_oracleIo)
#endif
        ++entry.fallbacks;
    Orig(c);
}
} // namespace
void hotCullingTotals(const char* phase){for(const auto& entry:entries)note(phase,entry);}
void hotCullingBoot(bool on){for(auto& entry:entries)entry.disabled=hotFunctionDisabled(entry.address);groupOn.store(on);}
void setHotCulling(bool on){groupOn.store(on);hotCullingTotals("culling");}
bool hotCullingOn(){return groupOn.load();}
void hle_SphereCullHot(Ctx& c){runDirect<sphereCull,f_7FD2900C_orig>(entries[0],c);}
void hle_BoxCullHot(Ctx& c){runDirect<boxCull,f_7FD29220_orig>(entries[1],c);}
void hle_ObjectCullHot(Ctx& c){runDirect<objectCull,f_7FD2934C_orig>(entries[2],c);}

// RL-NX (Stage111): Four 100%-leaf native HLEs attacking the top Core 1 profile & rd32Vm/rd8Vm/gather-pipe callers.
#if defined(__SWITCH__)
namespace {
inline const u8* fastReadSpanLeaf(u32 a, u32 n) {
    if (inArenaN(a, n)) [[likely]] return arenaPtr(a);
    const u32 o = a - kVmStart;
    if (o < kVmLen) {
        const u32 off = a & 0xFFFu;
        if (off + n <= 0x1000u) [[likely]] {
            const u8* p = g_vmRead[o >> 12];
            if (p) [[likely]] return p + off;
        }
    } else if (a - 0xE0000000u <= 0x4000u - n) {
        return g_lockedCache + (a & 0x3FFFu);
    }
    return nullptr;
}
inline u8* fastWriteSpanLeaf(u32 a, u32 n) {
    if (inArenaN(a, n)) [[likely]] return arenaPtr(a);
    const u32 o = a - kVmStart;
    if (o < kVmLen) {
        const u32 off = a & 0xFFFu;
        if (off + n <= 0x1000u) [[likely]] {
            u8* p = g_vmWrite[o >> 12];
            if (p) [[likely]] return p + off;
        }
    } else if (a - 0xE0000000u <= 0x4000u - n) {
        return g_lockedCache + (a & 0x3FFFu);
    }
    return nullptr;
}
inline void stBe16Leaf(u8* p, u16 v) {
    const u16 be = __builtin_bswap16(v);
    memcpy(p, &be, 2);
}
} // namespace

// 0x8000538C: byte-by-byte memmove(dst=r3, src=r4, len=r5) — 19% of all Core 1 rd8Vm.
void hle_MemmoveHot(Ctx& c) {
#if defined(RL_NX_ORACLE)
    oracleProbe(0x8000538Cu, c);
#endif
    const u32 dst = c.r[3], src = c.r[4], len = c.r[5];
    if (!RT_WATCHING()) [[likely]] {
        if (len == 0) {
            c.r[4] = (src >= dst) ? (src - 1u) : src;
            return;
        }
        if (u8* d = fastWriteSpanLeaf(dst, len)) {
            if (const u8* s = fastReadSpanLeaf(src, len)) {
                memmove(d, s, len);
                c.r[4] = (src >= dst) ? (src + len - 1u) : src;
                return;
            }
        }
        // Multi-page non-overlapping fast path (e.g. VM -> MEM1 or VM -> VM across 4 KiB boundaries).
        if (len <= 0x100000u && (src + len <= dst || dst + len <= src)) {
            u32 sA = src, dA = dst, rem = len;
            bool ok = true;
            // First validate all pages so fallback has zero partial writes.
            for (u32 remV = rem, sV = sA, dV = dA; remV;) {
                const u32 sChunk = inArena(sV) ? std::min(remV, kGuestRamSize - ((sV ^ kGuestRamBase) & 0x1FFFFFFFu)) : std::min(remV, 0x1000u - (sV & 0xFFFu));
                const u32 dChunk = inArena(dV) ? std::min(remV, kGuestRamSize - ((dV ^ kGuestRamBase) & 0x1FFFFFFFu)) : std::min(remV, 0x1000u - (dV & 0xFFFu));
                const u32 ch = std::min(sChunk, dChunk);
                if (!ch || !fastReadSpanLeaf(sV, ch) || !fastWriteSpanLeaf(dV, ch)) { ok = false; break; }
                sV += ch; dV += ch; remV -= ch;
            }
            if (ok) {
                while (rem) {
                    const u32 sChunk = inArena(sA) ? std::min(rem, kGuestRamSize - ((sA ^ kGuestRamBase) & 0x1FFFFFFFu)) : std::min(rem, 0x1000u - (sA & 0xFFFu));
                    const u32 dChunk = inArena(dA) ? std::min(rem, kGuestRamSize - ((dA ^ kGuestRamBase) & 0x1FFFFFFFu)) : std::min(rem, 0x1000u - (dA & 0xFFFu));
                    const u32 ch = std::min(sChunk, dChunk);
                    memcpy(fastWriteSpanLeaf(dA, ch), fastReadSpanLeaf(sA, ch), ch);
                    sA += ch; dA += ch; rem -= ch;
                }
                c.r[4] = (src >= dst) ? (src + len - 1u) : src;
                return;
            }
        }
    }
    f_8000538C_orig(c);
}

// 0x7FCC20A4: 8x18 triangle-strip grid index emitter (304 wrP -> single 1,176-byte gxNativeFifoAppend).
#if defined(__SWITCH__) && (defined(__aarch64__) || defined(RL_NX_PCTEST))
extern "C" bool rlnxNativeCore2(void(*workerRun)(void*), void* workerCtx, void(*callerRun)(void*), void* callerCtx); // RL-NX (Stage160)
template<unsigned Rows, unsigned Pairs, bool Advance=true>
static inline void writeGrid140Raw(u8* out, u32 first, u32 step) noexcept { // RL-NX (Stage160)
    u32 start=(first&65535u)*65537u, st=(step&65535u)*65537u;
    const uint32x4_t inc=vdupq_n_u32(65537u);
    for (unsigned y=0;y<Rows;++y) {
        *out++=0x98; *out++=0; *out++=2*Pairs;
        uint32x4_t pair=vcombine_u32(vdup_n_u32(start),vdup_n_u32(start+st));
        for (unsigned i=0;i<Pairs;++i,out+=16) {
            vst1q_u8(out,vrev32q_u8(vreinterpretq_u8_u32(pair)));
            pair=vaddq_u32(pair,inc);
        }
        if constexpr(Advance) start+=st;
    }
}
template<unsigned Rows, unsigned Pairs, bool Advance=true>
static void writeGrid140(Ctx& c, u8* packet, u8* scratch, unsigned before, bool haltedDirect=false) { // RL-NX (Stage154)
    // Two identical BE words per vertex. Advance packed words as unsigned
    // 32-bit lanes so a low-half overflow carries exactly as in the guest.
    // RL-NX (Stage139): tile state and geometry share one raw reservation.
    const unsigned size=before+Rows*(3+Pairs*16);
    u8* out=packet+before;
    u32 start=(c.r[3]&65535u)*65537u, step=(c.r[4]&65535u)*65537u;
    const uint32x4_t inc=vdupq_n_u32(65537u);
    for (unsigned y=0;y<Rows;++y) {
        *out++=0x98; *out++=0; *out++=2*Pairs;
        uint32x4_t pair=vcombine_u32(vdup_n_u32(start),vdup_n_u32(start+step));
        for (unsigned i=0;i<Pairs;++i,out+=16) {
            vst1q_u8(out,vrev32q_u8(vreinterpretq_u8_u32(pair)));
            pair=vaddq_u32(pair,inc);
        }
        if constexpr(Advance) start+=step;
    }
    gxCommitFinish(packet,scratch,size,haltedDirect); // RL-NX (Stage154)
    c.r[3]=start; c.r[4]=step;
    // RL-NX (Stage139): record the actual producer shape and destination.
    s136::note138(s136::Grid);
    s136::note138(Rows==1?s136::Emit4:Rows==2?s136::Emit6:Rows==4?s136::Emit10:s136::Emit18);
    if(packet!=scratch) s136::note138(s136::DirectGrid);
}
template<unsigned Rows, unsigned Pairs, bool Advance=true>
static void gridPacket138(Ctx& c) {
    u8 scratch[Rows*(3+Pairs*16)];
    bool haltedDirect=false; // RL-NX (Stage154)
    u8* dst=gxCommitSpace(scratch,sizeof(scratch),haltedDirect);
    writeGrid140<Rows,Pairs,Advance>(c,dst,scratch,0,haltedDirect);
}
#endif
void hle_GridStrip8x18Hot(Ctx& c) {
#if defined(RL_NX_ORACLE)
    oracleProbe(0x7FCC20A4u, c);
#endif
    if (gxNativeFifoReady() && !RT_WATCHING()) [[likely]] {
#if defined(__SWITCH__) && (defined(__aarch64__) || defined(RL_NX_PCTEST))
        if (!g_oracleIo && s136::on(s136::Stage138)) return gridPacket138<8,9>(c);
#endif
        u32 r3 = (c.r[3] << 16) | (c.r[3] & 0xFFFFu);
        const u32 r4 = (c.r[4] << 16) | (c.r[4] & 0xFFFFu);
        constexpr u32 kStep = 0x00010001u;
        u8 scratch[8 * 147];
        u8* buf = gxPacketSpace(scratch,sizeof(scratch));
        u8* p = buf;
        for (int strip = 0; strip < 8; ++strip) {
            u32 r6 = r3;
            u32 r7 = r3 + r4;
            p[0] = 0x98u;
            p[1] = 0x00u;
            p[2] = 0x12u;
            p += 3;
            for (int v = 0; v < 9; ++v) {
                const u32 b6 = __builtin_bswap32(r6);
                const u32 b7 = __builtin_bswap32(r7);
                memcpy(p + 0, &b6, 4);
                memcpy(p + 4, &b6, 4);
                memcpy(p + 8, &b7, 4);
                memcpy(p + 12, &b7, 4);
                p += 16;
                r6 += kStep;
                r7 += kStep;
            }
            r3 += r4;
        }
        gxPacketFinish(buf, scratch, sizeof(scratch));
        c.r[3] = r3;
        c.r[4] = r4;
        return;
    }
    f_7FCC20A4_orig(c);
}

// 0x7FCC33C4: QPS terrain strip vertex emitter (0.303 ms/f -> tight loop + single gxNativeFifoAppend).
void hle_TerrainStrip33C4Hot(Ctx& c) {
#if defined(RL_NX_ORACLE)
    oracleProbe(0x7FCC33C4u, c);
#endif
    const u32 count = c.r[5];
    if (gxNativeFifoReady() && !RT_WATCHING() && c.gqr[6] == 0x10050707u && c.gqr[7] == 0x00060006u &&
        count > 0 && count <= 256u) [[likely]] {
        const u32 sp = c.r[1];
        if (inArenaN(sp + 8u, 16u)) [[likely]] {
            const u8* st = arenaPtr(sp + 8u);
            const u32 r11 = ld32be(st + 0);
            const u32 r12 = ld32be(st + 4);
            const u32 r31 = ld32be(st + 8);
            const u32 r30 = ld32be(st + 12);
            const u8* p11 = fastReadSpanLeaf(r11 + 12u, 4u);
            const u8* p12 = fastReadSpanLeaf(r12 + 12u, 4u);
            const u8* p31 = fastReadSpanLeaf(r31 + 12u, 4u);
            const u8* p30 = fastReadSpanLeaf(r30 + 12u, 4u);
            if (p11 && p12 && p31 && p30) [[likely]] {
                u32 r28 = ld32be(p11);
                const u32 r25 = u32(s32(ld32be(p12)) * 7);
                u32 r26 = ld32be(p31);
                u32 r27 = ld32be(p30);
                u32 r3 = c.r[3], r4 = c.r[4], r6 = c.r[6], r8 = c.r[8], r9 = c.r[9], r10 = c.r[10];
                const float f5 = bflt(ld32be(arenaPtr(0x80099230u)));
                u8 scratch[256 * 11];
                u8* buf = gxPacketSpace(scratch,count * 11u);
                u8* out = buf;
                float lastF2 = 0.0f, lastP2 = 0.0f;
                bool ok = true;
                // Stage137: prove both linear segments once. Cross-page spans
                // keep the exact leaf checks, including the single row rewind.
                const u32 first = r26 && r26 < count ? r26 : count;
                const u8* colors = fastReadSpanLeaf(r27,count);
                const u8* row0 = fastReadSpanLeaf(r28,first*7u-3u);
                const u8* row1 = first<count ? fastReadSpanLeaf(r28+first*7u-r25,(count-first)*7u-3u) : nullptr;
                for (u32 i = 0; i < count; ++i) {
                    const u8* row = i<first ? row0 : row1;
                    const u8* vptr = row ? row+7u*(i<first ? i : i-first) : fastReadSpanLeaf(r28,4u);
                    const u8* cptr = colors ? colors+i : fastReadSpanLeaf(r27,1u);
                    if (!vptr || !cptr) [[unlikely]] { ok = false; break; }
                    float f2 = float(s8(vptr[0]));
                    const float p2 = float(s8(vptr[1]));
                    if (s32(r8) > 0) {
                        const float t = float(u16(s32(r8) >> 11)) * (1.0f / 65536.0f);
                        f2 = fmaf(f5 - f2, t * t, f2);
                    }
                    float q = f2 * 128.0f;
                    if (!(q >= -32768.0f)) q = -32768.0f;
                    if (q > 32767.0f) q = 32767.0f;
                    stBe16Leaf(out + 0, u16(r3));
                    stBe16Leaf(out + 2, u16(s16(s32(q))));
                    stBe16Leaf(out + 4, u16(r4));
                    out[6] = *cptr;
                    out[7] = 0xFFu;
                    out[8] = vptr[1];
                    out[9] = vptr[2];
                    out[10] = vptr[3];
                    out += 11;
                    lastF2 = f2;
                    lastP2 = p2;
                    r3 += r6;
                    r8 += r9;
                    r9 += r10;
                    r28 += 7u;
                    r27 += 1u;
                    if (--r26 == 0u) r28 -= r25;
                }
                if (ok) [[likely]] {
                    gxPacketFinish(buf, scratch, count * 11u);
                    wr32(r11 + 12u, r28);
                    wr32(r30 + 12u, r27);
                    wr32(r31 + 12u, r26);
                    c.r[3] = r3;
                    c.f[2] = s2d(fbits(lastF2));
                    c.ps1[2] = s2d(fbits(lastP2));
                    return;
                }
            }
        }
    }
    f_7FCC33C4_orig(c);
}

// 0x7FD28EEC: 6-plane sphere frustum cull (#1 caller of rd32Vm — replaces 28 VM lookups with 2).
void hle_SphereFrustum6Hot(Ctx& c) {
#if defined(RL_NX_ORACLE)
    oracleProbe(0x7FD28EECu, c);
#endif
    const u8* planes = fastReadSpanLeaf(c.r[3], 96u);
    const u8* center = fastReadSpanLeaf(c.r[4], 12u);
    if (planes && center && c.gqr[0] == 0u) [[likely]] {
        const float x = bflt(ld32be(center + 0));
        const float y = bflt(ld32be(center + 4));
        const float z = bflt(ld32be(center + 8));
        const float r = bflt(d2s(c.f[1]));
        c.f[2] = s2d(fbits(z));
        c.ps1[2] = 1.0;
        for (int i = 0; i < 6; ++i) {
            const u8* pl = planes + i * 16;
            const float nx = bflt(ld32be(pl + 0));
            const float ny = bflt(ld32be(pl + 4));
            const float nz = bflt(ld32be(pl + 8));
            const float d  = bflt(ld32be(pl + 12));
            const float dot = (nx * x + ny * y) + nz * z;
            if (dot < d - r) {
                c.r[3] = 0u;
                return;
            }
        }
        c.r[3] = 1u;
        return;
    }
    f_7FD28EEC_orig(c);
}

// RL-NX (Stage112): 0x7FD27108 — Locked-Cache 3x4 + normal matrix push (41.9% of Core 1 wr32NonArena + 0.208 ms/f self).
void hle_MatrixCachePushHot(Ctx& c) {
#if defined(RL_NX_ORACLE)
    oracleProbe(0x7FD27108u, c);
#endif
    if (!RT_WATCHING() && c.gqr[0] == 0u) [[likely]] {
        u8* const lc = g_lockedCache;
        u32 r12 = ld32be(lc + 0x2068u) - 1u;
        u32 r6 = ld32be(lc + 0x2064u);
        if (s32(r12) < 0) {
            u32 r30 = ld32be(lc + 0x2070u);
            u32 r31 = ld32be(lc + 0x2060u);
            r12 = ld32be(lc + 0x206Cu);
            const bool zero = (r30 == 0u);
            r30 ^= 1u;
            u32 r7 = zero ? 0xE0000060u : 0xE0001060u;
            const u32 r10 = r6 - r7;
            r6 = zero ? 0xE0001060u : 0xE0000060u;
            const u32 r11 = r10 >> 5;
            const u32 r8 = (r11 >> 2) & 0x1Fu;
            r7 = ((r7 | 2u) & 0xFFFFFFF3u) | ((r11 << 2) & 0x0Cu);
            const u32 r9 = r31 | r8;
            mtspr(c, 922, r9);
            mtspr(c, 923, r7);
            r31 += r10;
            st32be(lc + 0x2070u, r30);
            st32be(lc + 0x2060u, r31);
        }
        const u32 dstOff = r6 - 0xE0000000u;
        if (dstOff <= 0x4000u - 0x84u) [[likely]] {
            u8* const dst = lc + dstOff;
            st32be(lc + 0x2064u, r6 + c.r[3]);
            st32be(lc + 0x2068u, r12);
            // RL-NX (Stage164): Load f7 in BE directly (eliminates double bswap) and use direct double cast.
            u32 f7be;
            std::memcpy(&f7be, arenaPtr(0x8009AAC0u), 4);
#if defined(__aarch64__) || defined(RL_NX_PC_NEON)
            const uint8x16_t raw0 = vld1q_u8(lc + 0);
            const uint8x16_t raw1 = vld1q_u8(lc + 16);
            const uint8x16_t raw2 = vld1q_u8(lc + 32);
            vst1q_u8(dst + 0, raw0);
            vst1q_u8(dst + 16, raw1);
            vst1q_u8(dst + 32, raw2);
            const float32x4_t row0 = vreinterpretq_f32_u8(vrev32q_u8(raw0));
            const float32x4_t row1 = vreinterpretq_f32_u8(vrev32q_u8(raw1));
            const float32x4_t row2 = vreinterpretq_f32_u8(vrev32q_u8(raw2));
            const float f0 = vgetq_lane_f32(row0, 0);
            const float f2 = vgetq_lane_f32(row1, 0);
            const float f4 = vgetq_lane_f32(row2, 0);
            const float sq = fmaF(f4, f4, fmaF(f2, f2, f0 * f0));
            const float inv = frsqrteF(sq);
            // Store +0x54, +0x64, +0x74: (col0, col1, col2, f7)
            vst1q_u8(dst + 0x54, vreinterpretq_u8_u32(vsetq_lane_u32(f7be, vreinterpretq_u32_u8(raw0), 3)));
            vst1q_u8(dst + 0x64, vreinterpretq_u8_u32(vsetq_lane_u32(f7be, vreinterpretq_u32_u8(raw1), 3)));
            vst1q_u8(dst + 0x74, vreinterpretq_u8_u32(vsetq_lane_u32(f7be, vreinterpretq_u32_u8(raw2), 3)));
            // Scale by inv and store 3x3 normal matrix at +0x30, +0x3C, +0x48
            const float32x4_t s0 = vmulq_n_f32(row0, inv);
            const float32x4_t s1 = vmulq_n_f32(row1, inv);
            const float32x4_t s2 = vmulq_n_f32(row2, inv);
            const uint8x16_t b0 = vrev32q_u8(vreinterpretq_u8_f32(s0));
            const uint8x16_t b1 = vrev32q_u8(vreinterpretq_u8_f32(s1));
            const uint8x16_t b2 = vrev32q_u8(vreinterpretq_u8_f32(s2));
            vst1_u8(dst + 0x30, vget_low_u8(b0));
            vst1q_lane_u32(reinterpret_cast<u32*>(dst + 0x38), vreinterpretq_u32_u8(b0), 2);
            vst1_u8(dst + 0x3C, vget_low_u8(b1));
            vst1q_lane_u32(reinterpret_cast<u32*>(dst + 0x44), vreinterpretq_u32_u8(b1), 2);
            vst1_u8(dst + 0x48, vget_low_u8(b2));
            vst1q_lane_u32(reinterpret_cast<u32*>(dst + 0x50), vreinterpretq_u32_u8(b2), 2);
            c.f[1] = double(vgetq_lane_f32(s0, 2));
            c.ps1[1] = double(vgetq_lane_f32(s0, 3));
            c.f[2] = double(vgetq_lane_f32(s1, 0));
            c.ps1[2] = double(vgetq_lane_f32(s1, 1));
#else
            const u32 f7bits = __builtin_bswap32(f7be);
            memcpy(dst, lc, 48);
            float m[12];
            for (int i = 0; i < 12; ++i) m[i] = bflt(ld32be(lc + 4 * i));
            for (int row = 0; row < 3; ++row) {
                u8* q = dst + 0x54 + row * 16;
                st32be(q + 0, fbits(m[row * 4 + 0]));
                st32be(q + 4, fbits(m[row * 4 + 1]));
                st32be(q + 8, fbits(m[row * 4 + 2]));
                st32be(q + 12, f7bits);
            }
            const float inv = frsqrteF(fmaF(m[8], m[8], fmaF(m[4], m[4], m[0] * m[0])));
            for (int i = 0; i < 12; ++i) m[i] *= inv;
            for (int row = 0; row < 3; ++row) {
                u8* q = dst + 0x30 + row * 12;
                st32be(q + 0, fbits(m[row * 4 + 0]));
                st32be(q + 4, fbits(m[row * 4 + 1]));
                st32be(q + 8, fbits(m[row * 4 + 2]));
            }
            c.f[1] = s2d(fbits(m[2]));
            c.ps1[1] = s2d(fbits(m[3]));
            c.f[2] = s2d(fbits(m[4]));
            c.ps1[2] = s2d(fbits(m[5]));
#endif
            return;
        }
    }
    f_7FD27108_orig(c);
}

// RL-NX (Stage112): 0x7FCEB9EC — 8x8 quad grid emitter (0.374 ms/f self + 1,280 wrP -> single 3,584-byte gxNativeFifoAppend).
void hle_QuadGrid8x8Hot(Ctx& c) {
#if defined(RL_NX_ORACLE)
    oracleProbe(0x7FCEB9ECu, c);
#endif
    if (gxNativeFifoReady() && !RT_WATCHING()) [[likely]] {
        const u32 savedLr = c.lr;
        const u32 sp = c.r[1];
        const u32 obj = c.r[3];
        const u32 posAddr = c.r[4];
        const u8* posPtr = fastReadSpanLeaf(posAddr, 12u);
        const u8* objPtr = fastReadSpanLeaf(obj + 0x20u, 4u);
        if (posPtr && objPtr && inArenaN(sp - 0x78u, 0x80u)) [[likely]] {
            const float argF1 = bflt(d2s(c.f[1]));
            const float argF2 = bflt(d2s(c.f[2]));
            const u32 texId = ld32be(objPtr);
            const float baseX = bflt(ld32be(posPtr + 0));
            const float baseY = bflt(ld32be(posPtr + 4));
            const float baseZ = bflt(ld32be(posPtr + 8));
            const float c0 = bflt(ld32be(arenaPtr(0x8009EA20u + 0xFFFFAFACu)));
            const float c1 = bflt(ld32be(arenaPtr(0x8009EA20u + 0xFFFFAF58u)));
            const float c2 = bflt(ld32be(arenaPtr(0x8009EA20u + 0xFFFFAF5Cu)));
            const float stepX = argF1 / c0;
            const float stepZ = argF2 / c0;
            const float startX = baseX - c1 * argF1;
            const float startZ = baseZ - c1 * argF2;

            // Execute the 3 exact GX setup calls with matching stack frame.
            const u32 frameSp = sp - 0x78u;
            st32be(arenaPtr(sp + 4u), savedLr);
            st32be(arenaPtr(frameSp), sp);
            st32be(arenaPtr(frameSp + 0x38u), texId);
            c.r[1] = frameSp;
            c.r[3] = 1u;
            c.r[4] = frameSp + 0x38u;
            c.lr = 0x7FCEBA34u;
            f_800366EC(c);
            c.r[3] = 0u;
            c.lr = 0x7FCEBA68u;
            f_80037BB4(c);
            c.r[3] = 0x80u;
            c.r[4] = 0u;
            c.r[5] = 0x100u;
            c.lr = 0x7FCEBA78u;
            f_80033130(c);

            u8 scratch[8 * 8 * 56];
            u8* buf = gxPacketSpace(scratch,sizeof(scratch));
            u8* p = buf;
            const u32 yBe = __builtin_bswap32(fbits(baseY));
            float f4 = c2;
            float lastF1 = 0.0f, lastF2 = 0.0f;
            for (u32 r6 = 0; r6 < 8u; ++r6) {
                const float f1 = startX + f4;
                const float f0 = stepX + f1;
                const u32 x1Be = __builtin_bswap32(fbits(f1));
                const u32 x0Be = __builtin_bswap32(fbits(f0));
                const u8 u0 = u8(r6);
                const u8 u1 = u8(r6 + 1u);
                float f5 = c2;
                for (u32 r7 = 0; r7 < 8u; ++r7) {
                    const float f2 = startZ + f5;
                    f5 = f5 + stepZ;
                    const float f3 = stepZ + f2;
                    const u32 z2Be = __builtin_bswap32(fbits(f2));
                    const u32 z3Be = __builtin_bswap32(fbits(f3));
                    const u8 v0 = u8(r7);
                    const u8 v1 = u8(r7 + 1u);
                    // V0: (f1, baseY, f2, u0, v0)
                    memcpy(p + 0, &x1Be, 4); memcpy(p + 4, &yBe, 4); memcpy(p + 8, &z2Be, 4); p[12] = u0; p[13] = v0;
                    // V1: (f0, baseY, f2, u1, v0)
                    memcpy(p + 14, &x0Be, 4); memcpy(p + 18, &yBe, 4); memcpy(p + 22, &z2Be, 4); p[26] = u1; p[27] = v0;
                    // V2: (f0, baseY, f3, u1, v1)
                    memcpy(p + 28, &x0Be, 4); memcpy(p + 32, &yBe, 4); memcpy(p + 36, &z3Be, 4); p[40] = u1; p[41] = v1;
                    // V3: (f1, baseY, f3, u0, v1)
                    memcpy(p + 42, &x1Be, 4); memcpy(p + 46, &yBe, 4); memcpy(p + 50, &z3Be, 4); p[54] = u0; p[55] = v1;
                    p += 56;
                    lastF2 = f2;
                }
                lastF1 = f1;
                f4 = f4 + stepX;
            }
            gxPacketFinish(buf, scratch, sizeof(scratch));
            c.r[1] = sp;
            c.lr = savedLr;
            c.r[3] = 7u;
            c.r[4] = 8u;
            c.f[1] = s2d(fbits(lastF1));
            c.ps1[1] = s2d(fbits(lastF1));
            c.f[2] = s2d(fbits(lastF2));
            c.ps1[2] = s2d(fbits(lastF2));
            return;
        }
    }
    f_7FCEB9EC_orig(c);
}

// RL-NX (Stage112): 0x7FC8EE04 — 100%-leaf quaternion multiply (8.8% of Core 1 wr32NonArena).
void hle_QuatMulHot(Ctx& c) {
#if defined(RL_NX_ORACLE)
    oracleProbe(0x7FC8EE04u, c);
#endif
    if (!RT_WATCHING() && c.gqr[0] == 0u) [[likely]] {
        const u8* p1 = fastReadSpanLeaf(c.r[4], 16u);
        const u8* p2 = fastReadSpanLeaf(c.r[5], 16u);
        u8* dst = fastWriteSpanLeaf(c.r[3], 16u);
        if (p1 && p2 && dst) [[likely]] {
            const float x1 = bflt(ld32be(p1 + 0)), y1 = bflt(ld32be(p1 + 4));
            const float z1 = bflt(ld32be(p1 + 8)), w1 = bflt(ld32be(p1 + 12));
            const float x2 = bflt(ld32be(p2 + 0)), y2 = bflt(ld32be(p2 + 4));
            const float z2 = bflt(ld32be(p2 + 8)), w2 = bflt(ld32be(p2 + 12));
            const float dot = z1 * z2 + (x1 * x2 + y1 * y2);
            const float wo = w1 * w2 - dot;
            const float xo = fmaF(x1, w2, x2 * w1) + (y1 * z2 - z1 * y2);
            const float yo = fmaF(y1, w2, y2 * w1) + (z1 * x2 - x1 * z2);
            const float zo = fmaF(z1, w2, z2 * w1) + (x1 * y2 - x2 * y1);
            st32be(dst + 0, fbits(xo));
            st32be(dst + 4, fbits(yo));
            st32be(dst + 8, fbits(zo));
            st32be(dst + 12, fbits(wo));
            c.f[1] = s2d(fbits(x1));
            c.ps1[1] = s2d(fbits(y1));
            c.f[2] = s2d(fbits(z1));
            c.ps1[2] = s2d(fbits(w1));
            return;
        }
    }
    f_7FC8EE04_orig(c);
}

// RL-NX (Stage113): 0x7FCC21B4 (4x10), 0x7FCC2264 (2x6), 0x7FCC22E4 (1x4) — sibling triangle-strip grid emitters
// (21.9% of Core 1 gxGatherBurst). Same pattern as hle_GridStrip8x18Hot (17.7x speedup).
template<int Strips, int Pairs, bool AdvanceR3>
static inline void emitGridStripHot(Ctx& c) {
    u32 r3 = (c.r[3] << 16) | (c.r[3] & 0xFFFFu);
    const u32 r4 = (c.r[4] << 16) | (c.r[4] & 0xFFFFu);
    constexpr u32 kStep = 0x00010001u;
    constexpr u8 kVerts = u8(Pairs * 2);
    u8 scratch[Strips * (3 + Pairs * 16)];
    u8* buf = gxPacketSpace(scratch,sizeof(scratch));
    u8* p = buf;
    for (int strip = 0; strip < Strips; ++strip) {
        u32 r6 = r3;
        u32 r7 = r3 + r4;
        p[0] = 0x98u;
        p[1] = 0x00u;
        p[2] = kVerts;
        p += 3;
        for (int v = 0; v < Pairs; ++v) {
            const u32 b6 = __builtin_bswap32(r6);
            const u32 b7 = __builtin_bswap32(r7);
            memcpy(p + 0, &b6, 4);
            memcpy(p + 4, &b6, 4);
            memcpy(p + 8, &b7, 4);
            memcpy(p + 12, &b7, 4);
            p += 16;
            r6 += kStep;
            r7 += kStep;
        }
        if constexpr (AdvanceR3) r3 += r4;
    }
    gxPacketFinish(buf, scratch, sizeof(scratch));
    c.r[3] = r3;
    c.r[4] = r4;
}

void hle_GridStrip4x10Hot(Ctx& c) {
#if defined(RL_NX_ORACLE)
    oracleProbe(0x7FCC21B4u, c);
#endif
    if (gxNativeFifoReady() && !RT_WATCHING()) [[likely]] {
#if defined(__SWITCH__) && (defined(__aarch64__) || defined(RL_NX_PCTEST))
        if (!g_oracleIo && s136::on(s136::Stage138)) return gridPacket138<4,5>(c);
#endif
        emitGridStripHot<4, 5, true>(c);
        return;
    }
    f_7FCC21B4_orig(c);
}

void hle_GridStrip2x6Hot(Ctx& c) {
#if defined(RL_NX_ORACLE)
    oracleProbe(0x7FCC2264u, c);
#endif
    if (gxNativeFifoReady() && !RT_WATCHING()) [[likely]] {
#if defined(__SWITCH__) && (defined(__aarch64__) || defined(RL_NX_PCTEST))
        if (!g_oracleIo && s136::on(s136::Stage138)) return gridPacket138<2,3>(c);
#endif
        emitGridStripHot<2, 3, true>(c);
        return;
    }
    f_7FCC2264_orig(c);
}

void hle_GridStrip1x4Hot(Ctx& c) {
#if defined(RL_NX_ORACLE)
    oracleProbe(0x7FCC22E4u, c);
#endif
    if (gxNativeFifoReady() && !RT_WATCHING()) [[likely]] {
#if defined(__SWITCH__) && (defined(__aarch64__) || defined(RL_NX_PCTEST))
        if (!g_oracleIo && s136::on(s136::Stage138)) return gridPacket138<1,2,false>(c);
#endif
        emitGridStripHot<1, 2, false>(c);
        return;
    }
    f_7FCC22E4_orig(c);
}

// RL-NX (Stage113): Shared quantize/emit helpers for QPS terrain strip emitters 0x7FCC3494 and 0x7FCC37DC.
// RL-NX (Stage139/154): fast 7FCC068C path for plain tiles. Hoist chain-invariant
// spans (stack, data, callback, constants, cache, width, matrix) once per 32-tile
// chain, defer the 68B stack mirror to tile 0 only, and write directly into halted MEM1.
#if defined(__SWITCH__) && (defined(__aarch64__) || defined(RL_NX_PCTEST)) && !defined(RL_NX_ORACLE)
struct TileEnv154 {
    static constexpr u32 state=0x7FDF5E60, table=0x7FDCB5A8;
    u32 sp=0;
    u8* stack=nullptr;
    u32 maskBase=0, maskStride=0, texBase=0, imageBase=0;
    bool textured=false;
    u32 width=0, xfReg=0;
    double mul=0, add=0, scale=0, one=0, zero=0;
    u8* cache=nullptr;
};

static bool initTileEnv154(Ctx& c, TileEnv154& e) {
    if (g_irqPending || g_trace || g_oracleIo || RT_WATCHING() || !gxNativeFifoReady()) return false;
    e.sp=c.r[1]-160;
    e.stack=nativeSpan(e.sp,168,true);
    if (!e.stack || e.sp-0x80000000u>=kGuestRamSize) return false;
    auto read=[&](u32 a,u32 n) -> const u8* {
        const auto* p=nativeSpan(a,n,false);
        return p && !nativeOverlap(p,n,e.stack,168) ? p : nullptr;
    };
    auto half=[](const u8* p){return (u32(p[0])<<8)|p[1];};
    auto* data=read(TileEnv154::state+0x98,0x72);
    auto* global=read(0x80095B60,4);
    if (!data || !global || data[0x71]) return false;
    auto* callback=read(ld32be(global)+0x4F0,4);
    if (!callback || ld32be(callback)) return false;
    e.maskStride=ld32be(data);
    e.maskBase=ld32be(data+4);
    e.texBase=ld32be(data+0x10);
    e.imageBase=ld32be(data+0x4C);
    e.textured=(c.r[4]&3)>=2;
    if (e.textured) {
        auto* width=read(c.r[5]+0x34,2);
        auto* matrix=read(c.r[5]+0x47C,2);
        auto* constants=read(0x80099170,80);
        auto* last=read(TileEnv154::state+0x374,4);
        e.cache=nativeSpan(TileEnv154::state+0x374,4,true);
        if (!width || !matrix || !constants || !last || !e.cache || last!=e.cache) return false;
        if (ld32be(constants+0x20)!=0x43300000 || ld32be(constants+0x24)!=0x80000000) return false;
        e.width=half(width);
        e.xfReg=(half(matrix)*2+9)*4;
        e.mul=s2d(ld32be(constants+0x48));
        e.add=s2d(ld32be(constants+0x3C));
        e.scale=s2d(ld32be(constants+0x4C));
        e.one=s2d(ld32be(constants+0x44));
        e.zero=s2d(ld32be(constants+0x0C));
    }
    return true;
}

static bool emitPlainTile154(Ctx& c, const TileEnv154& e, bool writeStackFrame, bool ignoreIrq = false) {
    if (!ignoreIrq && g_irqPending) return false;
    auto read=[&](u32 a,u32 n) -> const u8* {
        const auto* p=nativeSpan(a,n,false);
        return p && !nativeOverlap(p,n,e.stack,168) ? p : nullptr;
    };
    auto half=[](const u8* p){return (u32(p[0])<<8)|p[1];};
    auto* tile=read(c.r[3],12);
    if (!tile) return false;
    const u32 x=half(tile+4), y=half(tile+6);
    if ((x|y)&0x8000) return false;
    auto* mask=read(e.maskBase+4*((x>>5)+y*e.maskStride),4);
    if (!mask || (ld32be(mask)&(1u<<(x&31)))) return false;
    const u32 entry=TileEnv154::table+4*tile[0];
    auto* fn=read(entry,4);
    if (!fn) return false;
    const u32 target=ld32be(fn);
    if (target!=0x7FCC20A4 && target!=0x7FCC21B4 && target!=0x7FCC2264 && target!=0x7FCC22E4)
        return false;
    const u32 first=half(tile+8), step=half(tile+10);
    const unsigned gridBytes=target==0x7FCC20A4 ? 8*(3+9*16) :
                             target==0x7FCC21B4 ? 4*(3+5*16) :
                             target==0x7FCC2264 ? 2*(3+3*16) : 3+2*16;
    u8 scratch[42+8*(3+9*16)];
    u8* prefix=nullptr;
    bool haltedDirect=false;
    unsigned size=0;
    if (e.textured) {
        if (nativeOverlap(e.cache,4,tile,12) || nativeOverlap(e.cache,4,fn,4)) return false;
        auto* tex=read(e.texBase+4*(x+y*e.width),4);
        if (!tex) return false;
        const u32 material=half(tex);
        const bool changeRow=half(e.cache+2)!=y;
        const bool changeMaterial=u32(s32(s16(half(e.cache))))!=material;
        u32 bp=0;
        if (changeMaterial) {
            auto* image=read(e.imageBase+32*material+12,4);
            if (!image || nativeOverlap(e.cache,4,image,4)) return false;
            bp=0x94000000u|(ld32be(image)&0xFFFFFFu);
        }
        const unsigned header=(changeRow?37:21)+(changeMaterial?5:0);
        // RL-NX (Stage154): no fallback below this point — write directly into halted MEM1.
        prefix=gxCommitSpace(scratch,gridBytes+header,haltedDirect);
        auto put=[&](u32 v) {st32be(prefix+size,v);size+=4;};
        prefix[size++]=0x10;
        put((changeRow?0x70000u:0x30000u)|e.xfReg);
        const double tx=rsingle(e.add+rsingle(e.mul*double(x*128)));
        put(d2s(e.one)); put(d2s(e.zero)); put(d2s(e.zero)); put(d2s(rsingle(tx*e.scale)));
        auto reg=[&](unsigned i,double v){c.f[i]=c.ps1[i]=v;};
        st32be(e.stack+0x48,0x43300000); st32be(e.stack+0x4C,(x*128)^0x80000000);
        if (changeRow) {
            const double ty=rsingle(rsingle(e.add+rsingle(e.mul*double(y*128)))*e.scale);
            put(d2s(e.zero)); put(d2s(e.zero)); put(d2s(e.one)); put(d2s(ty));
            st32be(e.stack+0x50,0x43300000); st32be(e.stack+0x54,(y*128)^0x80000000);
            reg(0,ty); reg(1,rsingle(tx*e.scale)); reg(2,e.scale);
            c.f[3]=bdbl(0x4330000080000000ull);
            reg(4,e.mul); reg(5,e.add); reg(6,e.zero); reg(7,e.one);
            st16beLeaf(e.cache+2,y);
        } else {
            reg(0,rsingle(tx*e.scale)); reg(1,tx); reg(2,e.mul); reg(3,e.add); reg(4,e.zero); reg(5,e.one);
        }
        if (changeMaterial) {prefix[size++]=0x61;put(bp);st16beLeaf(e.cache,material);}
        c.r[6]=TileEnv154::state+0x374;
    } else {
        prefix=gxCommitSpace(scratch,gridBytes,haltedDirect);
    }
    if (writeStackFrame) {
        st32be(e.stack,c.r[1]); st32be(e.stack+164,c.lr);
        for (unsigned i=0;i<10;++i) st32be(e.stack+104+4*i,c.r[22+i]);
        wr64S(memBase(),e.sp+144,dbits(c.f[30]));
        wr64S(memBase(),e.sp+152,dbits(c.f[31]));
    }
    for (unsigned i=5;i<=7;++i) {
        c.f[i]=s2d(d2s(c.f[i]));
        c.ps1[i]=s2d(d2s(c.ps1[i]));
    }
    c.ca=0; c.cr[0]=2; c.r[0]=TileEnv154::table; c.r[3]=first; c.r[4]=step; c.r[5]=entry; c.r[12]=target;
    switch(target) {
    case 0x7FCC20A4: writeGrid140<8,9>(c,prefix,scratch,size,haltedDirect); break;
    case 0x7FCC21B4: writeGrid140<4,5>(c,prefix,scratch,size,haltedDirect); break;
    case 0x7FCC2264: writeGrid140<2,3>(c,prefix,scratch,size,haltedDirect); break;
    default: writeGrid140<1,2,false>(c,prefix,scratch,size,haltedDirect); break;
    }
    s136::note138(s136::Tile);
    return true;
}

// Stage141/154. Continue only the material-list loop at 7FCC0EBC..7FCC0EF8.
// The generated caller reloads r18 and reads its link after returning. Leave
// it on the last completed node, including at a pager miss or IRQ boundary.
static void continueTiles141(Ctx& c, const TileEnv154& e) {
    if (c.lr!=0x7FCC0ED4 || c.r[27]!=0x7FDF5F20) return;
    auto* base=nativeSpan(c.r[27],4,false);
    auto* flags=nativeSpan(c.r[28]+4,2,false);
    if (!base || !flags || nativeOverlap(base,4,e.stack,168) || nativeOverlap(flags,2,e.stack,168) ||
        (e.textured && (nativeOverlap(base,4,e.cache,4) || nativeOverlap(flags,2,e.cache,4)))) return;
    const u32 tileArrBase=ld32be(base);
    const u32 tileFlags=(u32(flags[0])<<8)|flags[1];
    if (((tileFlags&3)>=2) != e.textured) return;
    // RL-NX (Stage156d/156e): For textured buckets (opaque non-overlapping heightmap tiles), pre-collect up to
    // 64 contiguous plain tiles with all fields resolved ONCE (zero duplicate nativeSpan/nativeOverlap calls!),
    // sort by (material, y, x), and emit directly. Only the final tile mirrors guest stack/FP scratch regs.
    if (e.textured) {
        struct PendingTile156 {
            u64 sortKey;
            u32 target, entry, bp;
            u16 x, y, first, step, material;
        };
        PendingTile156 batch[64];
        // RL-NX (Stage168): the sort moves one 8-byte key instead of the 32-byte record (0.06 ms/frame of stalls in 4931).
        // Key: matBucket (17 bits) | y (16) | x (16) | list position (6), so equal tiles now keep their list order.
        u64 keys[64];
        u8 order[64];
        unsigned count = 0;
        u32 curNode = c.r[18];
        auto read=[&](u32 a,u32 n) -> const u8* {
            const auto* p=nativeSpan(a,n,false);
            return p && !nativeOverlap(p,n,e.stack,168) ? p : nullptr;
        };
        auto half=[](const u8* p){return (u32(p[0])<<8)|p[1];};
        u32 cachedMat = u32(s32(s16(half(e.cache))));
        u32 cachedY = half(e.cache + 2);
        const u32 curMat = half(e.cache);
        for (; count < 64 && !g_irqPending; ) {
            auto* link=nativeSpan(curNode+2,2,false);
            if (!link) break;
            const u32 index=(u32(link[0])<<8)|link[1];
            if (!index) break;
            const u32 next=tileArrBase+12*index;
            if (!next || next==curNode) break;
            auto* tile=read(next,12);
            if (!tile || nativeOverlap(e.cache,4,tile,12)) break;
            __builtin_prefetch(memBase()+tileArrBase+12*half(tile+2),0,3); // RL-NX (Stage168): the tile after this one
            const u32 x=half(tile+4), y=half(tile+6);
            if ((x|y)&0x8000) break;
            __builtin_prefetch(memBase()+e.texBase+4*(x+y*e.width),0,3); // RL-NX (Stage168): read after the mask test
            auto* mask=read(e.maskBase+4*((x>>5)+y*e.maskStride),4);
            if (!mask || (ld32be(mask)&(1u<<(x&31)))) break;
            const u32 entry=TileEnv154::table+4*tile[0];
            auto* fn=read(entry,4);
            if (!fn || nativeOverlap(e.cache,4,fn,4)) break;
            const u32 target=ld32be(fn);
            if (target!=0x7FCC20A4 && target!=0x7FCC21B4 && target!=0x7FCC2264 && target!=0x7FCC22E4) break;
            auto* tex=read(e.texBase+4*(x+y*e.width),4);
            if (!tex) break;
            const u32 material=half(tex);
            auto* image=read(e.imageBase+32*material+12,4);
            if (!image || nativeOverlap(e.cache,4,image,4)) break;
            const u32 bp=0x94000000u|(ld32be(image)&0xFFFFFFu);
            const u64 matBucket = (material == curMat) ? 0ull : (1ull + u64(material));
            batch[count++] = {(matBucket << 32) | (u64(y) << 16) | u64(x),
                              target, entry, bp,
                              u16(x), u16(y), u16(half(tile+8)), u16(half(tile+10)), u16(material)};
            order[count - 1] = u8(count - 1);
            curNode = next;
        }
        if (count > 0) {
            const u32 tailNode = curNode;
            if (count > 1) {
                static_assert(sizeof(keys) / sizeof(keys[0]) == 64); // the position needs 6 bits
                for (unsigned i = 0; i < count; ++i) {
                    const u64 k = batch[i].sortKey;
                    keys[i] = (k << 6) | i; // k uses 49 bits
                }
                static constexpr unsigned gaps[3] = {17, 5, 1};
                for (unsigned gap : gaps) {
                    for (unsigned i = gap; i < count; ++i) {
                        const u64 key = keys[i];
                        unsigned j = i;
                        while (j >= gap && keys[j - gap] > key) {
                            keys[j] = keys[j - gap];
                            j -= gap;
                        }
                        keys[j] = key;
                    }
                }
                for (unsigned i = 0; i < count; ++i) order[i] = u8(keys[i] & 63u);
            }
            // RL-NX (Stage160/162): Terrain Strip Direct Offload (Core 1 -> Core 2 via 0x2A preemptive worker).
            // Lower threshold to count >= 4 (byte-balanced split, direct gxCommitSpace zero-copy when halted).
            if (count >= 4) {
                struct TileJob160 {
                    u32 offset, bp, target;
                    u16 x, y, first, step;
                    u8 flags; // bit0=changeRow, bit1=changeMaterial
                };
                TileJob160 jobs[64];
                u32 totalBytes = 0;
                for (unsigned i = 0; i < count; ++i) {
                    const auto& t = batch[order[i]];
                    const unsigned gridBytes = t.target==0x7FCC20A4 ? 8*(3+9*16) :
                                               t.target==0x7FCC21B4 ? 4*(3+5*16) :
                                               t.target==0x7FCC2264 ? 2*(3+3*16) : 3+2*16;
                    const bool changeRow = cachedY != t.y;
                    const bool changeMaterial = cachedMat != t.material;
                    const unsigned header = (changeRow ? 37u : 21u) + (changeMaterial ? 5u : 0u);
                    jobs[i] = {totalBytes, t.bp, t.target, t.x, t.y, t.first, t.step,
                               u8((changeRow ? 1u : 0u) | (changeMaterial ? 2u : 0u))};
                    totalBytes += header + gridBytes;
                    if (changeRow) cachedY = t.y;
                    if (changeMaterial) cachedMat = t.material;
                }
                // RL-NX (Stage161b): Plain static (not thread_local) — continueTiles141 only runs on the guest
                // thread, and 78 KiB in .tbss exceeded prof_switch.cpp's 32 KiB sampler stack (rc 0x559).
                static u8 s_tileBatchBuf[64 * (42 + 8 * (3 + 9 * 16))];
                bool haltedDirect = false;
                // RL-NX (Stage166): Raise direct-to-MEM1 cap to 128 KiB so all continueTiles141 batches (up to ~78 KiB)
                // write directly into MEM1 zero-copy instead of double-copying via gxNativeFifoAppend.
                u8* const outBuf = (totalBytes <= 131072u) ? gxCommitSpace(s_tileBatchBuf, totalBytes, haltedDirect) : s_tileBatchBuf;
                struct TileRange160 {
                    const TileJob160* jobs;
                    u8* buf;
                    const TileEnv154* env;
                    unsigned begin, end;
                };
                auto runRange = [](void* p) {
                    const auto& r = *static_cast<const TileRange160*>(p);
                    const auto& env = *r.env;
                    const u32 oneB = d2s(env.one), zeroB = d2s(env.zero);
                    for (unsigned i = r.begin; i < r.end; ++i) {
                        const auto& j = r.jobs[i];
                        u8* dst = r.buf + j.offset;
                        unsigned sz = 0;
                        auto put = [&](u32 v) { st32be(dst + sz, v); sz += 4; };
                        const bool changeRow = (j.flags & 1u) != 0;
                        const bool changeMaterial = (j.flags & 2u) != 0;
                        dst[sz++] = 0x10;
                        put((changeRow ? 0x70000u : 0x30000u) | env.xfReg);
                        const double tx = rsingle(env.add + rsingle(env.mul * double(u32(j.x) * 128u)));
                        put(oneB); put(zeroB); put(zeroB); put(d2s(rsingle(tx * env.scale)));
                        if (changeRow) {
                            const double ty = rsingle(rsingle(env.add + rsingle(env.mul * double(u32(j.y) * 128u))) * env.scale);
                            put(zeroB); put(zeroB); put(oneB); put(d2s(ty));
                        }
                        if (changeMaterial) {
                            dst[sz++] = 0x61;
                            put(j.bp);
                        }
                        switch (j.target) {
                        case 0x7FCC20A4: writeGrid140Raw<8,9>(dst + sz, j.first, j.step); break;
                        case 0x7FCC21B4: writeGrid140Raw<4,5>(dst + sz, j.first, j.step); break;
                        case 0x7FCC2264: writeGrid140Raw<2,3>(dst + sz, j.first, j.step); break;
                        default: writeGrid140Raw<1,2,false>(dst + sz, j.first, j.step); break;
                        }
                    }
                };
                // RL-NX (Stage167): offload only batches whose work outlasts the wake + join round trip. In 4931 the
                // jobs cost Core 1 0.40 ms/frame (own share + wait) for 0.41 ms of total work; the 1,536 B floor
                // was about 1 us of writing. Core 2 starts late, so Core 1 keeps the larger 60% share.
                static constexpr u32 kTileOffloadMin167 = 24576u;
                unsigned mid = count >> 1;
                if (totalBytes >= kTileOffloadMin167) {
                    const u32 splitBytes = (totalBytes * 3u) / 5u;
                    mid = 1u;
                    while (mid + 1u < count && jobs[mid].offset < splitBytes) ++mid;
                    TileRange160 c1Range{jobs, outBuf, &e, 0, mid};
                    TileRange160 c2Range{jobs, outBuf, &e, mid, count};
                    if (!rlnxNativeCore2(runRange, &c2Range, runRange, &c1Range)) {
                        TileRange160 allRange{jobs, outBuf, &e, 0, count};
                        runRange(&allRange);
                    }
                } else {
                    TileRange160 allRange{jobs, outBuf, &e, 0, count};
                    runRange(&allRange);
                }
                if (totalBytes <= 131072u) {
                    gxCommitFinish(outBuf, s_tileBatchBuf, totalBytes, haltedDirect);
                } else {
                    gxNativeFifoAppend(s_tileBatchBuf, totalBytes);
                }
                // Mirror final tile's guest stack / FP / GPR state identically to the scalar loop.
                const auto& lastJ = jobs[count - 1];
                const double tx = rsingle(e.add + rsingle(e.mul * double(u32(lastJ.x) * 128u)));
                if (lastJ.flags & 1u) {
                    const double ty = rsingle(rsingle(e.add + rsingle(e.mul * double(u32(lastJ.y) * 128u))) * e.scale);
                    auto reg=[&](unsigned ri,double v){c.f[ri]=c.ps1[ri]=v;};
                    st32be(e.stack+0x48,0x43300000); st32be(e.stack+0x4C,(u32(lastJ.x)*128u)^0x80000000u);
                    st32be(e.stack+0x50,0x43300000); st32be(e.stack+0x54,(u32(lastJ.y)*128u)^0x80000000u);
                    reg(0,ty); reg(1,rsingle(tx*e.scale)); reg(2,e.scale);
                    c.f[3]=bdbl(0x4330000080000000ull);
                    reg(4,e.mul); reg(5,e.add); reg(6,e.zero); reg(7,e.one);
                } else {
                    auto reg=[&](unsigned ri,double v){c.f[ri]=c.ps1[ri]=v;};
                    st32be(e.stack+0x48,0x43300000); st32be(e.stack+0x4C,(u32(lastJ.x)*128u)^0x80000000u);
                    reg(0,rsingle(tx*e.scale)); reg(1,tx); reg(2,e.mul); reg(3,e.add); reg(4,e.zero); reg(5,e.one);
                }
                u32 st3 = (lastJ.first & 65535u) * 65537u, st4 = (lastJ.step & 65535u) * 65537u;
                if (lastJ.target == 0x7FCC20A4) st3 += 8u * st4;
                else if (lastJ.target == 0x7FCC21B4) st3 += 4u * st4;
                else if (lastJ.target == 0x7FCC2264) st3 += 2u * st4;
                c.r[3] = st3; c.r[4] = st4;
                s136::note138(s136::Tile, count);
                s136::note138(s136::ChainTiles, count);
                s136::note138(s136::Grid, count);
            } else {
            u8 scratch[42+8*(3+9*16)];
            for (unsigned i = 0; i < count; ++i) {
                const auto& t = batch[order[i]];
                const unsigned gridBytes = t.target==0x7FCC20A4 ? 8*(3+9*16) :
                                           t.target==0x7FCC21B4 ? 4*(3+5*16) :
                                           t.target==0x7FCC2264 ? 2*(3+3*16) : 3+2*16;
                const bool changeRow = cachedY != t.y;
                const bool changeMaterial = cachedMat != t.material;
                const unsigned header = (changeRow ? 37u : 21u) + (changeMaterial ? 5u : 0u);
                bool haltedDirect = false;
                u8* prefix = gxCommitSpace(scratch, gridBytes + header, haltedDirect);
                unsigned size = 0;
                auto put = [&](u32 v) { st32be(prefix + size, v); size += 4; };
                prefix[size++] = 0x10;
                put((changeRow ? 0x70000u : 0x30000u) | e.xfReg);
                const double tx = rsingle(e.add + rsingle(e.mul * double(u32(t.x) * 128u)));
                put(d2s(e.one)); put(d2s(e.zero)); put(d2s(e.zero)); put(d2s(rsingle(tx * e.scale)));
                if (changeRow) {
                    const double ty = rsingle(rsingle(e.add + rsingle(e.mul * double(u32(t.y) * 128u))) * e.scale);
                    put(d2s(e.zero)); put(d2s(e.zero)); put(d2s(e.one)); put(d2s(ty));
                    cachedY = t.y;
                    if (i + 1 == count) {
                        auto reg=[&](unsigned ri,double v){c.f[ri]=c.ps1[ri]=v;};
                        st32be(e.stack+0x48,0x43300000); st32be(e.stack+0x4C,(u32(t.x)*128u)^0x80000000u);
                        st32be(e.stack+0x50,0x43300000); st32be(e.stack+0x54,(u32(t.y)*128u)^0x80000000u);
                        reg(0,ty); reg(1,rsingle(tx*e.scale)); reg(2,e.scale);
                        c.f[3]=bdbl(0x4330000080000000ull);
                        reg(4,e.mul); reg(5,e.add); reg(6,e.zero); reg(7,e.one);
                    }
                } else if (i + 1 == count) {
                    auto reg=[&](unsigned ri,double v){c.f[ri]=c.ps1[ri]=v;};
                    st32be(e.stack+0x48,0x43300000); st32be(e.stack+0x4C,(u32(t.x)*128u)^0x80000000u);
                    reg(0,rsingle(tx*e.scale)); reg(1,tx); reg(2,e.mul); reg(3,e.add); reg(4,e.zero); reg(5,e.one);
                }
                if (changeMaterial) {
                    prefix[size++] = 0x61;
                    put(t.bp);
                    cachedMat = t.material;
                }
                c.r[3] = t.first; c.r[4] = t.step;
                switch (t.target) {
                case 0x7FCC20A4: writeGrid140<8,9>(c,prefix,scratch,size,haltedDirect); break;
                case 0x7FCC21B4: writeGrid140<4,5>(c,prefix,scratch,size,haltedDirect); break;
                case 0x7FCC2264: writeGrid140<2,3>(c,prefix,scratch,size,haltedDirect); break;
                default: writeGrid140<1,2,false>(c,prefix,scratch,size,haltedDirect); break;
                }
                s136::note138(s136::Tile);
                s136::note138(s136::ChainTiles);
            }
            }
            st16beLeaf(e.cache, u16(cachedMat));
            st16beLeaf(e.cache + 2, u16(cachedY));
            for (unsigned ri = 5; ri <= 7; ++ri) {
                c.f[ri] = s2d(d2s(c.f[ri]));
                c.ps1[ri] = s2d(d2s(c.ps1[ri]));
            }
            const auto& lastT = batch[order[count - 1]];
            c.ca = 0; c.cr[0] = 2; c.r[0] = TileEnv154::table;
            c.r[5] = lastT.entry; c.r[6] = TileEnv154::state + 0x374; c.r[12] = lastT.target;
            c.r[18] = tailNode;
        }
        return;
    }
    for (unsigned i=1;i<32 && !g_irqPending;++i) {
        auto* link=nativeSpan(c.r[18]+2,2,false);
        if (!link) break;
        const u32 index=(u32(link[0])<<8)|link[1];
        if (!index) break;
        const u32 next=tileArrBase+12*index;
        if (!next || next==c.r[18]) break;
        const u32 r3=c.r[3],r4=c.r[4],r5=c.r[5],r6=c.r[6],r18=c.r[18];
        const double f1=c.f[1];
        c.r[3]=c.r[18]=next;
        c.r[4]=tileFlags;
        c.r[5]=c.r[30];
        c.r[6]=c.r[1]+24;
        c.f[1]=c.f[31];
        if (!emitPlainTile154(c,e,false)) {
            c.r[3]=r3; c.r[4]=r4; c.r[5]=r5; c.r[6]=r6; c.r[18]=r18;
            c.f[1]=f1;
            break;
        }
        s136::note138(s136::ChainTiles);
    }
}
// RL-NX (Stage173): the whole material list as one tile packet (gx/tile_packet.hpp): the first tile the guest passed and the
// chain after it. Replaces about 150 bytes of strips and matrix commands per tile with a 16-byte record. Guest-visible
// results (stack, cache words, registers) are those of emitPlainTile154 + continueTiles141 for the same tiles.
static bool tileList173(Ctx& c, const TileEnv154& e) {
    namespace tp=rlnx::tiles;
    if (c.lr!=0x7FCC0ED4 || c.r[27]!=0x7FDF5F20) return false;
    auto read=[&](u32 a,u32 n) -> const u8* {
        const auto* p=nativeSpan(a,n,false);
        return p && !nativeOverlap(p,n,e.stack,168) && !nativeOverlap(p,n,e.cache,4) ? p : nullptr;
    };
    auto half=[](const u8* p){return (u32(p[0])<<8)|p[1];};
    auto* base=read(c.r[27],4);
    auto* flags=read(c.r[28]+4,2);
    if (!base || !flags || (half(flags)&3)<2) return false;
    const u32 tileArrBase=ld32be(base);
    struct Pending { u32 target,entry,bp; u16 x,y,first,step,material; u8 kind; };
    constexpr unsigned kMax=255; // groups fit in a byte
    static Pending list[kMax];   // guest thread only
    static u32 keys[kMax];       // material bucket << 8 | list position
    // RL-NX (Stage175): when the list's material needed a new shader setup, 7FCC5688 has just loaded the first tile's texture,
    // while the cache word still names the last tile's of the list before. So only the first tile's texture may go first (and
    // unsent only if the cache names it too, as in the game's loop): the tiles of the cached one, put first and unsent, showed
    // the first tile's texture: square patches of the wrong rock or snow.
    const u32 cached=half(e.cache);
    u32 curMat=~0u;
    unsigned count=0;
    bool sorted=true;
    u32 node=c.r[3], tail=node;
    while (count<kMax) {
        auto* tile=read(node,12);
        if (!tile) break;
        const u32 x=half(tile+4), y=half(tile+6);
        if ((x|y)&0x8000) break;
        __builtin_prefetch(memBase()+tileArrBase+12*half(tile+2),0,3);
        __builtin_prefetch(memBase()+e.texBase+4*(x+y*e.width),0,3);
        auto* mask=read(e.maskBase+4*((x>>5)+y*e.maskStride),4);
        if (!mask || (ld32be(mask)&(1u<<(x&31)))) break;
        const u32 entry=TileEnv154::table+4*tile[0];
        auto* fn=read(entry,4);
        if (!fn) break;
        const u32 target=ld32be(fn);
        const int kind=target==0x7FCC22E4 ? 0 : target==0x7FCC2264 ? 1 : target==0x7FCC21B4 ? 2 : target==0x7FCC20A4 ? 3 : -1;
        if (kind<0) break;
        const u32 first=half(tile+8), step=half(tile+10);
        if (first+(step+1u)*tp::side(kind)>0xFFFFu) break; // the guest's 16-bit sums would wrap
        auto* tex=read(e.texBase+4*(x+y*e.width),4);
        if (!tex) break;
        const u32 material=half(tex);
        if (!count) curMat=material;
        auto* image=read(e.imageBase+32*material+12,4);
        if (!image) break;
        list[count]={target,entry,0x94000000u|(ld32be(image)&0xFFFFFFu),u16(x),u16(y),u16(first),u16(step),u16(material),u8(kind)};
        const u32 key=((material==curMat ? 0u : 1u+material)<<8)|count;
        if (count && key<keys[count-1]) sorted=false;
        keys[count++]=key;
        tail=node;
        const u32 index=half(tile+2), next=tileArrBase+12*index;
        if (g_irqPending || !index || !next || next==node) break;
        node=next;
    }
    if (!count) return false;
    if (!sorted) {
        for (unsigned gap : {57u,23u,10u,4u,1u}) for (unsigned i=gap;i<count;++i) {
            const u32 k=keys[i];
            unsigned j=i;
            for (;j>=gap && keys[j-gap]>k;j-=gap) keys[j]=keys[j-gap];
            keys[j]=k;
        }
    }
    unsigned groups=0;
    for (unsigned i=0;i<count;++i) groups+=!i || (keys[i]>>8)!=(keys[i-1]>>8);
    // nothing below can fail
    static u8 scratch[tp::bytes(kMax,kMax)];
    const u32 size=tp::bytes(groups,count);
    bool haltedDirect=false;
    u8* const out=gxCommitSpace(scratch,size,haltedDirect);
    const tp::Header h{tp::kOpcode,u8(groups),u16(count),e.xfReg,d2s(e.one),d2s(e.zero)};
    memcpy(out,&h,sizeof h);
    u8* g=out+sizeof h;
    u8* t=g+groups*sizeof(tp::Group);
    const auto along=[&](u32 v){ return rsingle(rsingle(e.add+rsingle(e.mul*double(v*128u)))*e.scale); };
    u32 lastY=~0u, tyBits=0, prevY=half(e.cache+2);
    for (unsigned i=0;i<count;) {
        const u32 bucket=keys[i]>>8;
        tp::Group group{bucket || curMat!=cached ? list[keys[i]&255u].bp : 0u,0};
        for (;i<count && (keys[i]>>8)==bucket;++i,++group.count,t+=sizeof(tp::Tile)) {
            const auto& p=list[keys[i]&255u];
            if (p.y!=lastY) { lastY=p.y; tyBits=d2s(along(p.y)); }
            const tp::Tile rec{d2s(along(p.x)),tyBits,p.first,p.step,p.kind};
            memcpy(t,&rec,sizeof rec);
            if (i+1u<count) prevY=p.y;
        }
        memcpy(g,&group,sizeof group);
        g+=sizeof group;
    }
    gxCommitFinish(out,scratch,size,haltedDirect);
    const auto& last=list[keys[count-1]&255u];
    st32be(e.stack,c.r[1]); st32be(e.stack+164,c.lr);
    for (unsigned i=0;i<10;++i) st32be(e.stack+104+4*i,c.r[22+i]);
    wr64S(memBase(),e.sp+144,dbits(c.f[30]));
    wr64S(memBase(),e.sp+152,dbits(c.f[31]));
    auto reg=[&](unsigned i,double v){c.f[i]=c.ps1[i]=v;};
    const double tx=rsingle(e.add+rsingle(e.mul*double(u32(last.x)*128u)));
    st32be(e.stack+0x48,0x43300000); st32be(e.stack+0x4C,(u32(last.x)*128u)^0x80000000u);
    if (last.y!=prevY) {
        st32be(e.stack+0x50,0x43300000); st32be(e.stack+0x54,(u32(last.y)*128u)^0x80000000u);
        reg(0,along(last.y)); reg(1,rsingle(tx*e.scale)); reg(2,e.scale);
        c.f[3]=bdbl(0x4330000080000000ull);
        reg(4,e.mul); reg(5,e.add); reg(6,e.zero); reg(7,e.one);
    } else {
        reg(0,rsingle(tx*e.scale)); reg(1,tx); reg(2,e.mul); reg(3,e.add); reg(4,e.zero); reg(5,e.one);
    }
    for (unsigned i=5;i<=7;++i) { c.f[i]=s2d(d2s(c.f[i])); c.ps1[i]=s2d(d2s(c.ps1[i])); }
    st16beLeaf(e.cache,last.material);
    st16beLeaf(e.cache+2,last.y);
    const u32 step=u32(last.step)*65537u;
    c.r[3]=u32(last.first)*65537u+(last.kind ? tp::side(last.kind)*step : 0u);
    c.r[4]=step; c.r[5]=last.entry; c.r[6]=TileEnv154::state+0x374; c.r[12]=last.target;
    c.ca=0; c.cr[0]=2; c.r[0]=TileEnv154::table;
    c.r[18]=tail;
    s136::note138(s136::Tile,count);
    s136::note138(s136::ChainTiles,count-1);
    s136::note138(s136::Grid,count);
    return true;
}
#endif

#if defined(RL_NX_PCTEST)
// RL-NX (Stage175): R2_TILE_CHECK=1 with R2_TILE_NATIVE=0: what each tile must be drawn with, compared by the bridge and Aurora
// right after its strips (gx_bridge.cpp, BP 7F marker; command_processor.cpp debug kind 99).
struct TileExpect175 { u32 image3, tx, ty, xy, first; };
TileExpect175 g_tileExpect175[65536];
static void tileCheck175(Ctx& c, u32 tileAddr, u32 flagsArg, u32 lvl) {
    static u32 seq=0;
    if ((flagsArg&3)<2) return;
    auto half=[](const u8* p){return (u32(p[0])<<8)|p[1];};
    const u8* tile=nativeSpan(tileAddr,12,false);
    const u8* st=nativeSpan(TileEnv154::state+0xA8,0x40,false); // +A8 word table, +E4 texture objects
    const u8* w=nativeSpan(lvl+0x34,2,false);
    if (!tile || !st || !w) return;
    const u32 x=half(tile+4), y=half(tile+6);
    const u8* tex=nativeSpan(ld32be(st)+4*(x+y*half(w)),4,false);
    if (!tex) return;
    const u8* image=nativeSpan(ld32be(st+0x3C)+32*half(tex)+12,4,false);
    const u8* k=nativeSpan(0x80099170,80,false);
    if (!image || !k) return;
    const double mul=s2d(ld32be(k+0x48)), add=s2d(ld32be(k+0x3C)), scale=s2d(ld32be(k+0x4C));
    const auto along=[&](u32 v){ return d2s(rsingle(rsingle(add+rsingle(mul*double(v*128u)))*scale)); };
    const u32 n=seq++&0xFFFF;
    g_tileExpect175[n]={ld32be(image)&0xFFFFFFu,along(x),along(y),x|(y<<16),u32(c.r[3])};
    u8 m[5]={0x61,0x7F,0x17,u8(n>>8),u8(n)};
    gxNativeFifoAppend(m,5);
}
#endif
void hle_TerrainTile139(Ctx& c) {
#if defined(__SWITCH__) && (defined(__aarch64__) || defined(RL_NX_PCTEST)) && !defined(RL_NX_ORACLE)
    if (s136::on(s136::Stage138)) {
        const bool caller=c.r[3]==c.r[18] && c.r[5]==c.r[30] && c.r[6]==c.r[1]+24;
        const auto start145=s145::start<s145::Tiles>();
        TileEnv154 env;
#if defined(RL_NX_PCTEST)
        static const bool original=[]{ const char* v=getenv("R2_TILE_NATIVE"); return v && *v=='0'; }(); // RL-NX (Stage175): the game's own tile code
        const bool ready=!original && initTileEnv154(c,env);
#else
        const bool ready=initTileEnv154(c,env);
#endif
        if (ready && caller && env.textured && gxTilePacketsOk() && tileList173(c,env)) { // RL-NX (Stage173)
            s145::finish(start145,s145::Tiles,s145::TileTicks);
            return;
        }
        if (ready && emitPlainTile154(c,env,true)) {
            if (caller) continueTiles141(c,env);
            s145::finish(start145,s145::Tiles,s145::TileTicks);
            return;
        }
    }
#endif
#if defined(RL_NX_PCTEST) // RL-NX (Stage175)
    static const bool check=[]{ const char* v=getenv("R2_TILE_CHECK"); return v && *v=='1'; }();
    if (check) {
        const u32 tile=c.r[3], flagsArg=c.r[4], lvl=c.r[5];
        f_7FCC068C_orig(c);
        tileCheck175(c,tile,flagsArg,lvl);
        return;
    }
#endif
    f_7FCC068C_orig(c);
}

// RL-NX (Stage113): 0x7FCC3494 — QPS terrain strip emitter (#1 active Core 1 function: 0.871 ms/f + 7.1% gxGatherBurst).
void hle_TerrainStrip3494Hot(Ctx& c) {
#if defined(RL_NX_ORACLE)
    oracleProbe(0x7FCC3494u, c);
#endif
    const s32 ctr = s32(c.r[5]) >> 1;
    if (gxNativeFifoReady() && !RT_WATCHING() && ctr > 0 && ctr <= 128 &&
        c.gqr[1] == 0x08070804u && c.gqr[2] == 0x07070807u && c.gqr[3] == 0x01040104u &&
        c.gqr[4] == 0x01060106u && c.gqr[5] == 0x00040004u && c.gqr[6] == 0x10050707u &&
        c.gqr[7] == 0x00060006u) [[likely]] {
        const u32 sp = c.r[1];
        if (inArenaN(sp + 8u, 16u)) [[likely]] {
            const u8* st = arenaPtr(sp + 8u);
            const u32 r11 = ld32be(st + 0);
            const u32 r12 = ld32be(st + 4);
            const u32 r31 = ld32be(st + 8);
            const u32 r30 = ld32be(st + 12);
            u8* w11 = fastWriteSpanLeaf(r11, 16u);
            const u8* p12 = fastReadSpanLeaf(r12, 16u);
            u8* w31 = fastWriteSpanLeaf(r31, 16u);
            u8* w30 = fastWriteSpanLeaf(r30, 16u);
            if (w11 && p12 && w31 && w30) [[likely]] {
                u32 r28 = ld32be(w11 + 0);
                u32 r27 = ld32be(w11 + 4);
                u32 r26 = ld32be(w11 + 12);
                u32 r25 = ld32be(w30 + 0);
                u32 r24 = ld32be(w30 + 4);
                u32 r23 = ld32be(w30 + 12);
                u32 r22 = ld32be(w31 + 4);
                u32 r21 = ld32be(w31 + 12);
                const u32 r20 = u32(s32(ld32be(p12 + 4)) * 7);
                const u32 r19 = u32(s32(ld32be(p12 + 12)) * 7);
                const float f29 = bflt(ld32be(arenaPtr(0x80099234u)));
                const float f28 = f29 - f29;
                const u8 blendFull = qU8Leaf(f29, 256.0f);
                const u8 blendZero = qU8Leaf(f28, 256.0f);
                u32 r3 = c.r[3], r4 = c.r[4], r6 = c.r[6], r7 = c.r[7], r8 = c.r[8], r9 = c.r[9], r10 = c.r[10];
                u8 scratch[257 * 11];
                u8* buf=scratch;
#ifdef __SWITCH__
                // RL-NX (Stage163): Reserve exact strip byte count instead of full 2827B scratch so direct commit hits near ring wrap.
                const u32 stripMaxBytes = (u32(ctr) * 2u + 1u) * 11u;
                if(s136::on(s136::Stage138)) buf=gxPacketSpace(scratch, stripMaxBytes);
#endif
                u8* out = buf;
                bool ok = true;
                const bool fast142 = s136::on(s136::Stage138);
                u32 blended = 0;

                // RL-NX (Stage154): Hoist linear span proofs for c23/c24/c25 and v26/v27/v28 (1-2 segments each),
                // eliminating 2-6 fastReadSpanLeaf() calls per vertex while falling back on cross-page spans.
                const u32 n26 = u32(ctr) * 2u + 1u;
                const bool rew26 = (r21 >= 2u) && ((r21 & 1u) == 0u) && (r21 < n26);
                const u32 w26 = rew26 ? r21 : n26;
                const u8* v26Seg0 = fastReadSpanLeaf(r26, w26 * 7u - 3u);
                const u8* v26Seg1 = rew26 ? fastReadSpanLeaf(r26 + w26 * 7u - r19, (n26 - w26) * 7u - 3u) : nullptr;
                const u32 w27 = (r22 && r22 < u32(ctr)) ? r22 : u32(ctr);
                const u8* v27Seg0 = fastReadSpanLeaf(r27, w27 * 7u - 3u);
                const u8* v27Seg1 = (w27 < u32(ctr)) ? fastReadSpanLeaf(r27 + w27 * 7u - r20, (u32(ctr) - w27) * 7u - 3u) : nullptr;
                const u8* v28Init = fastReadSpanLeaf(r28, 4u);
                const u8* c23Base = fastReadSpanLeaf(r23, n26);
                const u8* c24Base = fastReadSpanLeaf(r24, u32(ctr));
                const u8* c25Base = fastReadSpanLeaf(r25, u32(ctr) + 1u);
                u32 step26 = 0u;
                s32 curIter = 0;
                auto ptr26 = [&]() __attribute__((always_inline)) -> const u8* {
                    const u8* seg = step26 < w26 ? v26Seg0 : v26Seg1;
                    return seg ? seg + 7u * (step26 < w26 ? step26 : step26 - w26) : fastReadSpanLeaf(r26, 4u);
                };
                auto ptr27At = [&](u32 idx) __attribute__((always_inline)) -> const u8* {
                    const u8* seg = idx < w27 ? v27Seg0 : v27Seg1;
                    return seg ? seg + 7u * (idx < w27 ? idx : idx - w27) : nullptr;
                };
                auto ptr27 = [&]() __attribute__((always_inline)) -> const u8* {
                    const u8* p = ptr27At(u32(curIter));
                    return p ? p : fastReadSpanLeaf(r27, 4u);
                };
                auto ptr28 = [&]() __attribute__((always_inline)) -> const u8* {
                    const u8* p = (curIter == 0) ? v28Init : ptr27At(u32(curIter - 1));
                    return p ? p : fastReadSpanLeaf(r28, 4u);
                };
                auto ptrC23 = [&]() __attribute__((always_inline)) -> const u8* {
                    return c23Base ? c23Base + step26 : fastReadSpanLeaf(r23, 1u);
                };
                auto ptrC24 = [&]() __attribute__((always_inline)) -> const u8* {
                    return c24Base ? c24Base + u32(curIter) : fastReadSpanLeaf(r24, 1u);
                };
                auto ptrC25 = [&]() __attribute__((always_inline)) -> const u8* {
                    return c25Base ? c25Base + u32(curIter) : fastReadSpanLeaf(r25, 1u);
                };

                auto emitEven = [&]() __attribute__((always_inline)) -> bool {
                    if (s32(r8) >= 0x08000000) {
                        const u8* v28 = ptr28();
                        const u8* c25 = ptrC25();
                        if (!v28 || !c25) [[unlikely]] return false;
                        out = emitTerrainVertRaw(out, r3, r4, v28, c25, blendZero);
                    } else if (s32(r8) <= 0) {
                        const u8* v26 = ptr26();
                        const u8* c23 = ptrC23();
                        if (!v26 || !c23) [[unlikely]] return false;
                        out = emitTerrainVertRaw(out, r3, r4, v26, c23, blendFull);
                    } else {
                        const u8* v26 = ptr26();
                        const u8* c23 = ptrC23();
                        const u8* v28 = ptr28();
                        const u8* c25 = ptrC25();
                        if (!v26 || !c23 || !v28 || !c25) [[unlikely]] return false;
                        const float t = float(u16(s32(r8) >> 11)) * (1.0f / 65536.0f);
                        const float c0 = fmaF(float(c25[0]) - float(c23[0]), t, float(c23[0]));
                        ++blended;
                        out = mixStrip142(out,r3,r4,v26,v28,v28,r8 >> 11,c0,f29-t,fast142);
                    }
                    return true;
                };

                // RL-NX (Stage163): Pure unblended (r8 <= 0 everywhere) all-linear fast-path in 3494.
                // Quadratic r8(k) = r8 + k*r9 + k*(k-1)/2*r10 for k in [0, 2*ctr]:
                // If (r10 >= 0 && r8(0) <= 0 && r8(N) <= 0) or (r10 < 0 && r8(0) <= 0 && r9 <= 0),
                // and no s32 underflow, every single vertex takes the raw v26/c23 path with zero per-vertex branches!
                bool allRawLeZero = false;
                if (v26Seg0 && !rew26 && c23Base) {
                    const s64 N = s64(ctr) * 2;
                    const s64 sR8 = s32(r8), sR9 = s32(r9), sR10 = s32(r10);
                    const s64 endR8 = sR8 + N * sR9 + (N * (N - 1) / 2) * sR10;
                    if (sR8 <= 0 && endR8 <= 0 && endR8 >= -2147483648LL) {
                        if (sR10 >= 0) {
                            // Convex: minimum could dip below INT32_MIN only if r9 < 0
                            s64 minR8 = std::min(sR8, endR8);
                            if (sR10 > 0 && sR9 < 0) {
                                const s64 kMin = std::min(N, (-sR9 + sR10 - 1) / sR10); // RL-NX (Stage163): exact ceil div
                                minR8 = std::min(minR8, sR8 + kMin * sR9 + (kMin * (kMin - 1) / 2) * sR10);
                            }
                            if (minR8 >= -2147483648LL) allRawLeZero = true;
                        } else if (sR9 <= 0) {
                            // Concave & monotonically decreasing
                            allRawLeZero = true;
                        }
                    }
                }
                if (allRawLeZero) {
                    const u8* p26 = v26Seg0;
                    const u8* p23 = c23Base;
                    const u32 totalV = u32(ctr) * 2u + 1u;
                    for (u32 k = 0; k < totalV; ++k) {
                        out = emitTerrainVertRaw(out, r3, r4, p26, p23, blendFull);
                        p26 += 7u;
                        p23 += 1u;
                        if (k + 1u < totalV) {
                            r3 += r6;
                            r8 += r9;
                            r9 += r10;
                        }
                    }
                    // Advance state pointers identically to the general loop:
                    r26 += u32(ctr) * 14u;
                    r23 += u32(ctr) * 2u;
                    r21 -= u32(ctr) * 2u;
                    r24 += u32(ctr);
                    r25 += u32(ctr);
                    const u32 cU = u32(ctr);
                    if (cU > 0u) {
                        // Track r22/r27/r28 advances across ctr iterations (same as general loop)
                        for (s32 iter = 0; iter < ctr; ++iter) {
                            r28 = r27;
                            r27 += 7u;
                            r22 -= 1u;
                            if (r22 == 0u) r27 -= r20;
                        }
                    }
                } else {
                for (s32 iter = 0; iter < ctr; ++iter) {
                    curIter = iter;
                    if (!emitEven()) { ok = false; break; }
                    r3 += r6; r8 += r9; r9 += r10;
                    r26 += 7u; r23 += 1u; r21 -= 1u; ++step26;

                    if (s32(r8) <= 0) {
                        const u8* v26 = ptr26();
                        const u8* c23 = ptrC23();
                        if (!v26 || !c23) [[unlikely]] { ok = false; break; }
                        out = emitTerrainVertRaw(out, r3, r4, v26, c23, blendFull);
                    } else if (s32(r8) >= 0x08000000) {
                        if (s32(r7) == 0) {
                            const u8* v28 = ptr28();
                            const u8* c25 = ptrC25();
                            const u8* v27 = ptr27();
                            const u8* c24 = ptrC24();
                            if (!v28 || !c25 || !v27 || !c24) [[unlikely]] { ok = false; break; }
                            const float c0 = float(c25[0]) * 0.5f + float(c24[0]) * 0.5f;
                            ++blended;
                            out = mixStrip142(out,r3,r4,v28,v28,v27,65536u,c0,f28,fast142);
                        } else if (s32(r7) > 0) {
                            const u8* v27 = ptr27();
                            const u8* c24 = ptrC24();
                            if (!v27 || !c24) [[unlikely]] { ok = false; break; }
                            out = emitTerrainVertRaw(out, r3 + r7, r4, v27, c24, blendZero);
                        } else {
                            const u8* v28 = ptr28();
                            const u8* c25 = ptrC25();
                            if (!v28 || !c25) [[unlikely]] { ok = false; break; }
                            out = emitTerrainVertRaw(out, r3 + r7, r4, v28, c25, blendZero);
                        }
                    } else {
                        const u8* v26 = ptr26();
                        const u8* c23 = ptrC23();
                        const u8* v28 = ptr28();
                        const u8* c25 = ptrC25();
                        const u8* v27 = ptr27();
                        const u8* c24 = ptrC24();
                        if (!v26 || !c23 || !v28 || !c25 || !v27 || !c24) [[unlikely]] { ok = false; break; }
                        const float mc = float(c25[0]) * 0.5f + float(c24[0]) * 0.5f;
                        const float t = float(u16(s32(r8) >> 11)) * (1.0f / 65536.0f);
                        const float c0 = fmaF(mc - float(c23[0]), t, float(c23[0]));
                        ++blended;
                        out = mixStrip142(out,r3,r4,v26,v28,v27,r8 >> 11,c0,f29-t,fast142);
                    }
                    r3 += r6; r8 += r9; r9 += r10;
                    r28 = r27; r27 += 7u; r26 += 7u;
                    r25 += 1u; r24 += 1u; r23 += 1u; ++step26;
                    if (--r22 == 0u) r27 -= r20;
                    if (--r21 == 0u) r26 -= r19;
                }
                curIter = ctr;
                if (ok) ok = emitEven();
                }

                if (ok) [[likely]] {
                    r26 += 7u; r23 += 1u; r21 -= 1u;
                    st32be(w11 + 0, r28);
                    st32be(w11 + 4, r27);
                    st32be(w11 + 12, r26);
                    st32be(w30 + 0, r25);
                    st32be(w30 + 4, r24);
                    st32be(w30 + 12, r23);
                    st32be(w31 + 4, r22);
                    st32be(w31 + 12, r21);
                    if (fast142) {
                        s136::note138(s136::StripX,u32(ctr)*2u+1u);
                        s136::note138(s136::Blended,blended);
                    }
                    const u32 bytes=u32(out-buf);
#ifdef __SWITCH__
                    if (buf!=scratch) s136::note138(s136::Packet,bytes);
#endif
                    gxPacketFinish(buf,scratch,bytes);
                    c.r[3] = r3;
                    return;
                }
            }
        }
    }
    f_7FCC3494_orig(c);
}

// RL-NX (Stage113): 0x7FCC37DC — QPS terrain strip emitter (#4 active Core 1 function: 0.697 ms/f + 4.5% gxGatherBurst).
void hle_TerrainStrip37DCHot(Ctx& c) {
#if defined(RL_NX_ORACLE)
    oracleProbe(0x7FCC37DCu, c);
#endif
    const s32 ctr = s32(c.r[5]) >> 1;
    if (gxNativeFifoReady() && !RT_WATCHING() && ctr > 0 && ctr <= 128 &&
        c.gqr[1] == 0x08070804u && c.gqr[2] == 0x07070807u && c.gqr[3] == 0x01040104u &&
        c.gqr[4] == 0x01060106u && c.gqr[5] == 0x00040004u && c.gqr[6] == 0x10050707u &&
        c.gqr[7] == 0x00060006u) [[likely]] {
        const u32 sp = c.r[1];
        if (inArenaN(sp + 8u, 16u)) [[likely]] {
            const u8* st = arenaPtr(sp + 8u);
            const u32 r11 = ld32be(st + 0);
            const u32 r12 = ld32be(st + 4);
            const u32 r30 = ld32be(st + 8);
            const u32 r29 = ld32be(st + 12);
            u8* w11 = fastWriteSpanLeaf(r11, 16u);
            const u8* p12 = fastReadSpanLeaf(r12, 16u);
            u8* w30 = fastWriteSpanLeaf(r30, 16u);
            u8* w29 = fastWriteSpanLeaf(r29, 16u);
            if (w11 && p12 && w30 && w29) [[likely]] {
                u32 r28 = ld32be(w11 + 0);
                u32 r27 = ld32be(w11 + 8);
                u32 r26 = ld32be(w11 + 12);
                u32 r25 = ld32be(w29 + 0);
                u32 r24 = ld32be(w29 + 8);
                u32 r23 = ld32be(w29 + 12);
                u32 r22 = ld32be(w30 + 0);
                u32 r21 = ld32be(w30 + 8);
                u32 r20 = ld32be(w30 + 12);
                const u32 r19 = u32(s32(ld32be(p12 + 0)) * 7);
                const u32 r18 = u32(s32(ld32be(p12 + 12)) * 7);
                const float f29 = bflt(ld32be(arenaPtr(0x80099234u)));
                const float f28 = f29 - f29;
                const u8 blendFull = qU8Leaf(f29, 256.0f);
                const u8 blendZero = qU8Leaf(f28, 256.0f);
                u32 r3 = c.r[3], r4 = c.r[4], r6 = c.r[6], r7 = c.r[7], r8 = c.r[8], r9 = c.r[9], r10 = c.r[10];
                u8 scratch[257 * 11];
                u8* buf=scratch;
#ifdef __SWITCH__
                // RL-NX (Stage163): Reserve exact strip byte count instead of full 2827B scratch so direct commit hits near ring wrap.
                const u32 stripMaxBytes = (u32(ctr) * 2u + 1u) * 11u;
                if(s136::on(s136::Stage138)) buf=gxPacketSpace(scratch, stripMaxBytes);
#endif
                u8* out = buf;
                bool ok = true;
                const bool fast142 = s136::on(s136::Stage138);
                u32 blended = 0;

                // RL-NX (Stage154): Hoist linear span proofs for c23/c24/c25 and v26/v27/v28 before loop.
                const u32 n26 = u32(ctr) * 2u + 1u;
                const u32 nRow = u32(ctr) + 1u;
                const bool rew26 = (r20 >= 2u) && ((r20 & 1u) == 0u) && (r20 < n26);
                const u32 w26 = rew26 ? r20 : n26;
                const u8* v26Seg0 = fastReadSpanLeaf(r26, w26 * 7u - 3u);
                const u8* v26Seg1 = rew26 ? fastReadSpanLeaf(r26 + w26 * 7u - r18, (n26 - w26) * 7u - 3u) : nullptr;
                const u32 w28 = (r22 && r22 < nRow) ? r22 : nRow;
                const u8* v28Seg0 = fastReadSpanLeaf(r28, w28 * 7u - 3u);
                const u8* v28Seg1 = (w28 < nRow) ? fastReadSpanLeaf(r28 + w28 * 7u - r19, (nRow - w28) * 7u - 3u) : nullptr;
                const u32 w27 = (r21 && r21 < nRow) ? r21 : nRow;
                const u8* v27Seg0 = fastReadSpanLeaf(r27, w27 * 7u - 3u);
                const u8* v27Seg1 = (w27 < nRow) ? fastReadSpanLeaf(r27 + w27 * 7u - r19, (nRow - w27) * 7u - 3u) : nullptr;
                const u8* c23Base = fastReadSpanLeaf(r23, n26);
                const u8* c24Base = fastReadSpanLeaf(r24, nRow);
                const u8* c25Base = fastReadSpanLeaf(r25, nRow);
                u32 step26 = 0u, step28 = 0u, step27 = 0u;
                auto ptr26 = [&]() __attribute__((always_inline)) -> const u8* {
                    const u8* seg = step26 < w26 ? v26Seg0 : v26Seg1;
                    return seg ? seg + 7u * (step26 < w26 ? step26 : step26 - w26) : fastReadSpanLeaf(r26, 4u);
                };
                auto ptr28 = [&]() __attribute__((always_inline)) -> const u8* {
                    const u8* seg = step28 < w28 ? v28Seg0 : v28Seg1;
                    return seg ? seg + 7u * (step28 < w28 ? step28 : step28 - w28) : fastReadSpanLeaf(r28, 4u);
                };
                auto ptr27 = [&]() __attribute__((always_inline)) -> const u8* {
                    const u8* seg = step27 < w27 ? v27Seg0 : v27Seg1;
                    return seg ? seg + 7u * (step27 < w27 ? step27 : step27 - w27) : fastReadSpanLeaf(r27, 4u);
                };
                auto ptrC23 = [&]() __attribute__((always_inline)) -> const u8* {
                    return c23Base ? c23Base + step26 : fastReadSpanLeaf(r23, 1u);
                };
                auto ptrC24 = [&]() __attribute__((always_inline)) -> const u8* {
                    return c24Base ? c24Base + step27 : fastReadSpanLeaf(r24, 1u);
                };
                auto ptrC25 = [&]() __attribute__((always_inline)) -> const u8* {
                    return c25Base ? c25Base + step28 : fastReadSpanLeaf(r25, 1u);
                };

                // mode: 0 = head (r4-r7, v28/c25), 1 = mid (r4, avg), 2 = tail (r4+r7, v27/c24)
                auto emitVert = [&](int mode) __attribute__((always_inline)) -> bool {
                    if (s32(r8) <= 0) {
                        const u8* v26 = ptr26();
                        const u8* c23 = ptrC23();
                        if (!v26 || !c23) [[unlikely]] return false;
                        out = emitTerrainVertRaw(out, r3, r4, v26, c23, blendFull);
                    } else if (s32(r8) >= 0x08000000) {
                        if (mode == 0) {
                            const u8* v28 = ptr28();
                            const u8* c25 = ptrC25();
                            if (!v28 || !c25) [[unlikely]] return false;
                            out = emitTerrainVertRaw(out, r3, r4 - r7, v28, c25, blendZero);
                        } else if (mode == 2) {
                            const u8* v27 = ptr27();
                            const u8* c24 = ptrC24();
                            if (!v27 || !c24) [[unlikely]] return false;
                            out = emitTerrainVertRaw(out, r3, r4 + r7, v27, c24, blendZero);
                        } else {
                            const u8* v28 = ptr28();
                            const u8* c25 = ptrC25();
                            const u8* v27 = ptr27();
                            const u8* c24 = ptrC24();
                            if (!v28 || !c25 || !v27 || !c24) [[unlikely]] return false;
                            const float c0 = float(c25[0]) * 0.5f + float(c24[0]) * 0.5f;
                            ++blended;
                            out = mixStrip142(out,r3,r4,v28,v28,v27,65536u,c0,f28,fast142);
                        }
                    } else {
                        const u8* v26 = ptr26();
                        const u8* c23 = ptrC23();
                        const u8* v28 = ptr28();
                        const u8* c25 = ptrC25();
                        const u8* v27 = ptr27();
                        const u8* c24 = ptrC24();
                        if (!v26 || !c23 || !v28 || !c25 || !v27 || !c24) [[unlikely]] return false;
                        const float mc = float(c25[0]) * 0.5f + float(c24[0]) * 0.5f;
                        const float t = float(u16(s32(r8) >> 11)) * (1.0f / 65536.0f);
                        const float c0 = fmaF(mc - float(c23[0]), t, float(c23[0]));
                        ++blended;
                        out = mixStrip142(out,r3,r4,v26,v28,v27,r8 >> 11,c0,f29-t,fast142);
                    }
                    return true;
                };

                // RL-NX (Stage163): Pure unblended (r8 <= 0 everywhere) all-linear fast-path in 37DC.
                bool allRawLeZero = false;
                if (v26Seg0 && !rew26 && c23Base) {
                    const s64 N = s64(ctr) * 2;
                    const s64 sR8 = s32(r8), sR9 = s32(r9), sR10 = s32(r10);
                    const s64 endR8 = sR8 + N * sR9 + (N * (N - 1) / 2) * sR10;
                    if (sR8 <= 0 && endR8 <= 0 && endR8 >= -2147483648LL) {
                        if (sR10 >= 0) {
                            s64 minR8 = std::min(sR8, endR8);
                            if (sR10 > 0 && sR9 < 0) {
                                const s64 kMin = std::min(N, (-sR9 + sR10 - 1) / sR10); // RL-NX (Stage163): exact ceil div
                                minR8 = std::min(minR8, sR8 + kMin * sR9 + (kMin * (kMin - 1) / 2) * sR10);
                            }
                            if (minR8 >= -2147483648LL) allRawLeZero = true;
                        } else if (sR9 <= 0) {
                            allRawLeZero = true;
                        }
                    }
                }
                if (allRawLeZero) {
                    const u8* p26 = v26Seg0;
                    const u8* p23 = c23Base;
                    const u32 totalV = u32(ctr) * 2u + 1u;
                    for (u32 k = 0; k < totalV; ++k) {
                        out = emitTerrainVertRaw(out, r3, r4, p26, p23, blendFull);
                        p26 += 7u;
                        p23 += 1u;
                        if (k + 1u < totalV) {
                            r3 += r6;
                            r8 += r9;
                            r9 += r10;
                        }
                    }
                    r26 += u32(ctr) * 14u;
                    r23 += u32(ctr) * 2u;
                    r20 -= u32(ctr) * 2u;
                    r24 += u32(ctr);
                    r25 += u32(ctr);
                    for (s32 iter = 0; iter < ctr; ++iter) {
                        r28 += 7u;
                        if (--r22 == 0u) r28 -= r19;
                        r27 += 7u;
                        if (--r21 == 0u) r27 -= r19;
                    }
                } else {
                for (s32 iter = 0; iter < ctr; ++iter) {
                    if (!emitVert(iter == 0 ? 0 : 1)) { ok = false; break; }
                    r3 += r6; r8 += r9; r9 += r10;
                    r28 += 7u; r26 += 7u; r25 += 1u; r23 += 1u; ++step28; ++step26;
                    if (--r22 == 0u) r28 -= r19;
                    --r20;

                    if (!emitVert(1)) { ok = false; break; }
                    r3 += r6; r8 += r9; r9 += r10;
                    r27 += 7u; r26 += 7u; r24 += 1u; r23 += 1u; ++step27; ++step26;
                    if (--r21 == 0u) r27 -= r19;
                    if (--r20 == 0u) r26 -= r18;
                }
                if (ok) ok = emitVert(2);
                }

                if (ok) [[likely]] {
                    r26 += 7u; r23 += 1u; r20 -= 1u;
                    st32be(w11 + 0, r28);
                    st32be(w11 + 8, r27);
                    st32be(w11 + 12, r26);
                    st32be(w29 + 0, r25);
                    st32be(w29 + 8, r24);
                    st32be(w29 + 12, r23);
                    st32be(w30 + 0, r22);
                    st32be(w30 + 8, r21);
                    st32be(w30 + 12, r20);
                    if (fast142) {
                        s136::note138(s136::StripZ,u32(ctr)*2u+1u);
                        s136::note138(s136::Blended,blended);
                    }
                    const u32 bytes=u32(out-buf);
#ifdef __SWITCH__
                    if (buf!=scratch) s136::note138(s136::Packet,bytes);
#endif
                    gxPacketFinish(buf,scratch,bytes);
                    c.r[3] = r3;
                    return;
                }
            }
        }
    }
    f_7FCC37DC_orig(c);
}

// RL-NX (Stage115): 0x7FCC1B8C — Terrain triangle-strip index emitter (19.4% of wrSlow + 3.4% gxGatherBurst).
void hle_TerrainGrid1B8CHot(Ctx& c) {
#if defined(RL_NX_ORACLE)
    oracleProbe(0x7FCC1B8Cu, c);
#endif
    if (gxNativeFifoReady() && !RT_WATCHING()) [[likely]] {
        const u32 sp = c.r[1];
        const u8* pObj = fastReadSpanLeaf(c.r[3] + 0x44u, 2u);
        const u8* pStep = fastReadSpanLeaf(0x7FDF5E60u + 0x20u, 4u);
        if (pObj && pStep && inArenaN(sp - 0x48u, 0x50u)) [[likely]] {
            const u32 shift = c.r[4];
            const u32 objVal = u32((u16(pObj[0]) << 8) | pObj[1]);
            const u32 r7 = (shift & 0x20u) ? ((s32(objVal) < 0) ? ~0u : 0u) : u32(s32(objVal) >> (shift & 0x1Fu));
            const u32 r23 = ((r7 + 1u) << 1) & 0xFFFFFFFEu;
            const u32 stepRaw = ld32be(pStep);
            const u32 r24 = (shift & 0x20u) ? 0u : (stepRaw << (shift & 0x1Fu));
            if (s32(r24) > 0 && (0x80u / r24) < 255u) [[likely]] {
                const u32 savedLr = c.lr;
                const u32 frameSp = sp - 0x48u;
                const u32 r28 = (c.r[5] << 7) & 0xFFFFFF80u;
                const u32 r27 = r28 + 0x80u;
                u32 r25 = (c.r[6] << 7) & 0xFFFFFF80u;
                const u32 r26 = r25 + 0x80u;
                u32 r30 = c.r[7];
                const u32 r31 = c.r[8];
                st32be(arenaPtr(sp + 4u), savedLr);
                st32be(arenaPtr(frameSp), sp);
                c.r[1] = frameSp;
                c.r[3] = 0u;
                c.lr = 0x7FCC1BE0u;
                f_80037BB4(c);
                // RL-NX (Stage189): the block is drawn again for a shadow (HeightDecalsDraw). BP 7D, a register the console
                // does not have, tells Aurora to draw only the part under the shadow (shadow_cut.hpp). R2_SHADOW_CUT=0: all.
                static const bool cut189 = [] { const char* e = std::getenv("R2_SHADOW_CUT"); return !e || *e != '0'; }();
                const bool shadow = cut189 && savedLr == 0x7FCC5F18u && !g_oracleIo && gxTilePacketsOk();
                static constexpr u8 kOn189[5] = {0x61, 0x7D, 0, 0, 1}, kOff189[5] = {0x61, 0x7D, 0, 0, 0};
                if (shadow) gxNativeFifoAppend(kOn189, 5u);
                u32 lastR3 = c.r[3], lastR4 = c.r[4];
                u8 buf[256 * 12];
                while (s32(r25) < s32(r26)) {
                    c.r[3] = 0x98u;
                    c.r[4] = 0u;
                    c.r[5] = r23 & 0xFFFFu;
                    c.lr = 0x7FCC1C04u;
                    f_80033130(c);
                    u32 r3 = r30 & 0xFFFFu;
                    u32 r4 = r3 + r31;
                    u32 r0 = r28;
                    u8* out = buf;
                    while (s32(r0) <= s32(r27)) {
                        const u16 b3 = __builtin_bswap16(u16(r3));
                        const u16 b4 = __builtin_bswap16(u16(r4));
                        memcpy(out + 0, &b3, 2);
                        memcpy(out + 2, &b3, 2);
                        memcpy(out + 4, &b3, 2);
                        memcpy(out + 6, &b4, 2);
                        memcpy(out + 8, &b4, 2);
                        memcpy(out + 10, &b4, 2);
                        out += 12;
                        r0 += r24;
                        r3 += 1u;
                        r4 += 1u;
                    }
                    if (out != buf) gxNativeFifoAppend(buf, u32(out - buf));
                    lastR3 = r3;
                    lastR4 = r4;
                    r25 += r24;
                    r30 += r31;
                }
                if (shadow) gxNativeFifoAppend(kOff189, 5u); // RL-NX (Stage189)
                c.r[1] = sp;
                c.lr = savedLr;
                c.r[3] = lastR3;
                c.r[4] = lastR4;
                return;
            }
        }
    }
    f_7FCC1B8C_orig(c);
}

// RL-NX (Stage116): 0x7FCBED90 — 100%-leaf 2D terrain shadow/lightmap RLE decoder + 3x3 filter (0.500 ms/f).
void hle_TerrainShadowFilterHot(Ctx& c) {
#if defined(RL_NX_ORACLE)
    oracleProbe(0x7FCBED90u, c);
#endif
    const u32 sp = c.r[1];
    if (!g_trace && !RT_WATCHING() && inArenaN(sp + 8u, 12u)) [[likely]] {
        const u8* st = arenaPtr(sp + 8u);
        const u32 sA0 = ld32be(st + 0);
        const u32 sA4 = ld32be(st + 4);
        const u32 sA8 = ld32be(st + 8);
        const u8* g0 = fastReadSpanLeaf(0x7FDF5E60u + 0x80u, 4u);
        const u8* g1 = fastReadSpanLeaf(0x7FDF5E60u + 0x368u, 8u);
        if (g0 && g1) [[likely]] {
            const u32 tableArr = ld32be(g0);
            const u32 r5 = ld32be(g1 + 0);
            const u32 r22 = ld32be(g1 + 4);
            const u32 r23 = r5 + 1u;
            const u32 r24 = 0xFFu - r22;
            u32 r3 = c.r[3];
            const u32 r4 = c.r[4];
            u32 s30 = c.r[5] - 1u;
            const u32 r6 = c.r[6];
            u32 r7 = c.r[7];
            const u32 r8 = c.r[8];
            const u32 r9 = c.r[9];
            const u32 r10 = c.r[10];
            const u32 r15 = 1u - r6;
            const u32 s48 = u32(s32(r15) * s32(r6));
            const u32 s4C = sA0 - 2u;

            // RL-NX (Stage132): Hoist memBase() + inline inArenaN fast paths to eliminate 8-11
            // fastReadSpanLeaf/fastWriteSpanLeaf calls per pixel inside the triple-nested shadow filter loop.
            u8* const M = memBase();
            auto rd8Fast = [M](u32 a) __attribute__((always_inline)) -> u32 {
                if (inArenaN(a, 1u)) [[likely]] return arenaPtrM(M, a)[0];
                if (const u8* p = fastReadSpanLeaf(a, 1u)) [[likely]] return p[0];
                return rd8(M, a);
            };
            auto rd16Fast = [M](u32 a) __attribute__((always_inline)) -> u32 {
                if (inArenaN(a, 2u)) [[likely]] {
                    u16 v; memcpy(&v, arenaPtrM(M, a), 2); return __builtin_bswap16(v);
                }
                if (const u8* p = fastReadSpanLeaf(a, 2u)) [[likely]] {
                    u16 v; memcpy(&v, p, 2); return __builtin_bswap16(v);
                }
                return rd16(M, a);
            };
            auto rd32Fast = [M](u32 a) __attribute__((always_inline)) -> u32 {
                if (inArenaN(a, 4u)) [[likely]] return ld32be(arenaPtrM(M, a));
                if (const u8* p = fastReadSpanLeaf(a, 4u)) [[likely]] return ld32be(p);
                return rd32(M, a);
            };
            auto wr8Fast = [M](u32 a, u32 v) __attribute__((always_inline)) {
                if (inArenaN(a, 1u)) [[likely]] { arenaPtrM(M, a)[0] = u8(v); return; }
                if (u8* p = fastWriteSpanLeaf(a, 1u)) [[likely]] { p[0] = u8(v); return; }
                wr8(M, a, v);
            };
            auto decodeRow = [&](u32 rowPtr, u32 tbl, u32 col) __attribute__((always_inline)) -> u32 {
                const u8* rp = inArenaN(rowPtr + 4u, 3u) ? arenaPtrM(M, rowPtr + 4u) : fastReadSpanLeaf(rowPtr + 4u, 3u);
                u32 val = rp ? rp[0] : rd8Fast(rowPtr + 4u);
                const s32 cnt = rp ? s32(s8(rp[1])) : s32(s8(rd8Fast(rowPtr + 5u)));
                if (cnt > 0) {
                    const u32 extra = rp ? rp[2] : rd8Fast(rowPtr + 6u);
                    const u32 off = rd16Fast(tbl + ((col << 1) & 0xFFFFFFFEu)) + extra;
                    u32 ptr = tbl + off;
                    const u8* runPtr = inArenaN(ptr, u32(cnt)) ? arenaPtrM(M, ptr) : fastReadSpanLeaf(ptr, u32(cnt));
                    if (runPtr) [[likely]] {
                        for (s32 k = 0; k < cnt; ++k) {
                            const u32 b = runPtr[k];
                            if (s32(b) > s32(r5)) {
                                if (r23 == b) val = (val == 0u) ? r22 : r24;
                                break;
                            }
                            val ^= 0xFFu;
                        }
                    } else {
                        for (s32 k = 0; k < cnt; ++k) {
                            const u32 b = rd8Fast(ptr++);
                            if (s32(b) > s32(r5)) {
                                if (r23 == b) val = (val == 0u) ? r22 : r24;
                                break;
                            }
                            val ^= 0xFFu;
                        }
                    }
                }
                return val;
            };

            // Stage 142. Keep resident pointers only across callback-free pixels.
            // Stop at the first compressed run, row rewind or span boundary.
            const bool fast142 = s136::on(s136::Stage138) && r8 && r8 <= 128 && !(r8 & (r8-1));
            const unsigned shift142 = fast142 ? __builtin_ctz(r8) : 0;
            u32 flatPixels = 0, scalarPixels = 0;
            u32 r18 = rd32Fast(tableArr + u32((s32(sA4 - r8) >> 7) << 2));
            u32 r19 = rd32Fast(tableArr + u32((s32(sA4) >> 7) << 2));
            const u32 step0 = (s30 == 0u) ? s48 : r6;
            u32 s3C = r3 + u32(s32(step0) * 7);
            s30 -= 1u;
            const u32 step1 = (s30 == 0u) ? s48 : r6;
            u32 s38 = s3C + u32(s32(step1) * 7);
            u32 s40 = sA4;
            u32 r16 = c.r[16], r20 = c.r[20];

            // RL-NX (Stage164/166): Bit-exact Core 1 + Core 2 row-split (40%/60%) supporting BOTH MEM1 and resident VM
            // spans via nativeSpan() pre-resolution on Core 1 (safe while Core 1 joins synchronously).
            const u32 numRows = (s32(sA8) < s32(sA4) || s32(r8) <= 0)
                                    ? 0u
                                    : (u32(s32(sA8) - s32(sA4)) / r8 + 1u);
            const u8* const spanMem = (numRows >= 8u && s32(r8) > 0 && s32(sA0) > 0 && (sA0 & 1u) == 0u && sA0 <= 64u &&
                                       r6 > 0u && r6 <= 512u && r4 > 0u && r4 <= r6 && c.r[5] > 0u && c.r[5] <= r6)
                                          ? nativeSpan(r10, sA0 * 4u, false)
                                          : nullptr;
            if (spanMem) [[likely]] {
                const u32 numSpans = sA0 >> 1;
                u32 rowOutBytes = 0u;
                bool spanOk = true;
                for (u32 j = 0u; j < numSpans; ++j) {
                    const u32 spS = ld32be(spanMem + j * 8u);
                    const u32 spE = ld32be(spanMem + j * 8u + 4u) + 1u;
                    const u32 r26s = ((spS << 7) & 0xFFFFFF80u) - r8;
                    const u32 r17s = ((spE << 7) & 0xFFFFFF80u) + r8;
                    if (s32(r26s) <= s32(r17s)) {
                        const u32 cnt = u32(s32(r17s) - s32(r26s)) / r8 + 1u;
                        if (cnt > 0x100000u) { spanOk = false; break; }
                        rowOutBytes += cnt;
                    }
                }
                const s32 minTblIdx = s32(sA4 - r8) >> 7;
                const s32 maxTblIdx = s32(sA8 + r8) >> 7;
                const u32 tblCount = (minTblIdx <= maxTblIdx) ? u32(maxTblIdx - minTblIdx + 1) : 0u;
                const u32 ringCells = r6 * r6;
                const u32 ringBytes = 7u * ringCells;
                const u32 ringBase = r3 - 7u * ((r6 - r4) + (r6 - c.r[5]) * r6);
                const u64 totalOut64 = u64(numRows) * u64(rowOutBytes);
                u8* const outMem = (spanOk && rowOutBytes >= 2u && totalOut64 >= 1024u /* RL-NX (Stage167): below this the join costs more than the work */ && totalOut64 <= 0x1800000u && tblCount > 0u && tblCount <= 256u)
                                       ? nativeSpan(r7, u32(totalOut64), true)
                                       : nullptr;
                const u8* const tableMem = outMem ? nativeSpan(tableArr + u32(minTblIdx << 2), tblCount * 4u, false) : nullptr;
                const u8* const ringMem = tableMem ? nativeSpan(ringBase, ringBytes, false) : nullptr;
                if (ringMem) [[likely]] {
                    const u32 totalOutBytes = u32(totalOut64);
                    // Pre-resolve any non-MEM1 RLE table pointers referenced by tableMem (read-only, safe during join).
                    struct TblSpan166 { u32 guest; const u8* host; u32 len; };
                    TblSpan166 tblSpans[64];
                    u32 numTblSpans = 0u;
                    for (u32 ti = 0u; ti < tblCount; ++ti) {
                        const u32 tg = ld32be(tableMem + ti * 4u);
                        if (!tg || inArenaN(tg, 4u)) continue;
                        bool seen = false;
                        for (u32 k = 0u; k < numTblSpans; ++k) if (tblSpans[k].guest == tg) { seen = true; break; }
                        if (seen || numTblSpans >= 64u) continue;
                        const u8* th = nullptr;
                        u32 tlen = 0u;
                        for (u32 tryLen : { 0x10000u, 0x4000u, 0x1000u, 0x400u }) {
                            th = nativeSpan(tg, tryLen, false);
                            if (th) { tlen = tryLen; break; }
                        }
                        if (th) tblSpans[numTblSpans++] = {tg, th, tlen};
                    }
                    const u32 mid = std::max(1u, (numRows * 3u) / 5u); // RL-NX (Stage167): Core 1 keeps 60%, the worker wakes late
                    // Advance (s30, r3, s3C, s38) to row mid-1, mid, and numRows (for final c.r[3]).
                    u32 curS30 = s30, curR3 = r3, curS3C = s3C, curS38 = s38;
                    u32 prevS30 = 0, prevR3 = 0, prevS3C = 0, prevS38 = 0;
                    u32 midS30 = 0, midR3 = 0, midS3C = 0, midS38 = 0;
                    for (u32 k = 0u; k < numRows; ++k) {
                        if (k == mid - 1u) { prevS30 = curS30; prevR3 = curR3; prevS3C = curS3C; prevS38 = curS38; }
                        if (k == mid)      { midS30 = curS30;  midR3 = curR3;  midS3C = curS3C;  midS38 = curS38;  }
                        curS30 -= 1u;
                        curR3 = curS3C;
                        curS3C = curS38;
                        const u32 rStep = (curS30 == 0u) ? s48 : r6;
                        curS38 += u32(s32(rStep) * 7);
                    }
                    const u32 finalR3 = curR3;

                    auto resolveTbl = [M, &tblSpans, numTblSpans](u32 tbl, u32 off, u32 len) -> const u8* {
                        const u32 addr = tbl + off;
                        if (inArenaN(addr, len)) return arenaPtrM(M, addr);
                        for (u32 k = 0u; k < numTblSpans; ++k) {
                            if (tblSpans[k].guest == tbl && off <= tblSpans[k].len && tblSpans[k].len - off >= len)
                                return tblSpans[k].host + off;
                        }
                        return nullptr;
                    };
                    auto decodeRowSpan = [ringMem, ringBase, ringBytes, &resolveTbl, r5, r22, r23, r24](u32 rowPtr, u32 tbl, u32 col, bool& ok) -> u32 {
                        const u32 rOff = (rowPtr + 4u) - ringBase;
                        if (rOff > ringBytes || ringBytes - rOff < 3u) { ok = false; return 0u; }
                        const u8* rp = ringMem + rOff;
                        u32 val = rp[0];
                        const s32 cnt = s32(s8(rp[1]));
                        if (cnt > 0) {
                            const u32 extra = rp[2];
                            const u32 offInTbl = (col << 1) & 0xFFFFFFFEu;
                            const u8* offP = resolveTbl(tbl, offInTbl, 2u);
                            if (!offP) { ok = false; return 0u; }
                            u16 off16; std::memcpy(&off16, offP, 2);
                            const u32 runOff = u32(__builtin_bswap16(off16)) + extra;
                            const u8* runPtr = resolveTbl(tbl, runOff, u32(cnt));
                            if (!runPtr) { ok = false; return 0u; }
                            for (s32 k = 0; k < cnt; ++k) {
                                const u32 b = runPtr[k];
                                if (s32(b) > s32(r5)) {
                                    if (r23 == b) val = (val == 0u) ? r22 : r24;
                                    break;
                                }
                                val ^= 0xFFu;
                            }
                        }
                        return val;
                    };

                    // Compute exact (r16_mid, r20_mid) from the last 2 pixels of row mid - 1 (~20-40 ns).
                    bool seedOk = true;
                    u32 seedR16 = 0u, seedR20 = 0u;
                    {
                        const u32 s40p = sA4 + (mid - 1u) * r8;
                        const u32 pR21 = ld32be(tableMem + u32((s32(s40p - r8) >> 7) - minTblIdx) * 4u);
                        const u32 pR18 = ld32be(tableMem + u32((s32(s40p) >> 7) - minTblIdx) * 4u);
                        const u32 pR19 = ld32be(tableMem + u32((s32(s40p + r8) >> 7) - minTblIdx) * 4u);
                        u32 pr3 = prevR3, pr28 = prevS3C, pr29 = prevS38;
                        u32 ps44 = 0u, pr25 = r4, pixIdx = 0u;
                        const u32 need0 = rowOutBytes - 2u, need1 = rowOutBytes - 1u;
                        while (s32(ps44) < s32(sA0) && seedOk) {
                            const u32 spOff = ps44 * 4u;
                            const u32 spS = ld32be(spanMem + spOff);
                            const u32 spE = ld32be(spanMem + spOff + 4u) + 1u;
                            u32 pr26 = ((spS << 7) & 0xFFFFFF80u) - r8;
                            const u32 pr17 = ((spE << 7) & 0xFFFFFF80u) + r8;
                            while (s32(pr26) <= s32(pr17)) {
                                if (pixIdx == need0 || pixIdx == need1) {
                                    const u32 rOff5 = (pr3 + 5u) - ringBase;
                                    if (rOff5 > ringBytes || ringBytes - rOff5 < 2u) { seedOk = false; break; }
                                    u16 v5u; std::memcpy(&v5u, ringMem + rOff5, 2);
                                    const s32 v5 = s32(s16(__builtin_bswap16(v5u)));
                                    u32 r0;
                                    if (v5 < 0) {
                                        r0 = u32(-v5);
                                    } else {
                                        const u32 col = u32(s32(pr26) >> 7);
                                        const u32 v0 = decodeRowSpan(pr3, pR21, col, seedOk);
                                        const u32 v1 = decodeRowSpan(pr28, pR18, col, seedOk);
                                        const u32 v2 = decodeRowSpan(pr29, pR19, col, seedOk);
                                        if (!seedOk) break;
                                        r0 = v0 + ((v1 << 1) & 0xFFFFFFFEu) + v2;
                                    }
                                    if (pixIdx == need0) seedR16 = r0;
                                    else seedR20 = r0;
                                }
                                ++pixIdx;
                                pr25 -= 1u;
                                const u32 adv = (pr25 == 0u) ? r15 : 1u;
                                const u32 adv7 = u32(s32(adv) * 7);
                                pr3 += adv7; pr28 += adv7; pr29 += adv7;
                                pr26 += r8;
                            }
                            if (s32(ps44) < s32(s4C)) {
                                if (s32(pr25) <= 0) pr25 += r6;
                                const u32 gap = ld32be(spanMem + spOff + 8u) - ld32be(spanMem + spOff + 4u) - 1u;
                                const u32 gsh = (gap << 7) & 0xFFFFFF80u;
                                const u32 sh = (r9 & 0x20u) ? ((s32(gsh) < 0) ? ~0u : 0u) : u32(s32(gsh) >> (r9 & 0x1Fu));
                                u32 skip = sh - 3u;
                                pr25 -= skip;
                                if (s32(pr25) <= 0) skip -= r6;
                                const u32 skip7 = u32(s32(skip) * 7);
                                pr3 += skip7; pr28 += skip7; pr29 += skip7;
                            }
                            ps44 += 2u;
                        }
                    }

                    if (seedOk) [[likely]] {
                        struct ShadowSlice {
                            u8* M;
                            const u8* spanMem;
                            u8* outMem;
                            const u8* tableMem;
                            const u8* ringMem;
                            const TblSpan166* tblSpans;
                            u32 numTblSpans, ringBase, ringBytes, outBase, outBytes;
                            s32 minTblIdx;
                            u32 r5, r22, r23, r24, r4, r6, r8, r9, r15, s48, s4C, sA0;
                            bool fast142;
                            unsigned shift142;
                            u32 startRow, endRow;
                            u32 s30, r3, s3C, s38, s40, r7, r16, r20;
                            bool aborted;
                        };
                        auto runSlice = [](void* vp) {
                            auto& s = *static_cast<ShadowSlice*>(vp);
                            u8* const M = s.M;
                            auto resTbl = [&](u32 tbl, u32 off, u32 len) __attribute__((always_inline)) -> const u8* {
                                const u32 addr = tbl + off;
                                if (inArenaN(addr, len)) return arenaPtrM(M, addr);
                                for (u32 k = 0u; k < s.numTblSpans; ++k) {
                                    if (s.tblSpans[k].guest == tbl && off <= s.tblSpans[k].len && s.tblSpans[k].len - off >= len)
                                        return s.tblSpans[k].host + off;
                                }
                                return nullptr;
                            };
                            auto dec = [&](u32 rowPtr, u32 tbl, u32 col) __attribute__((always_inline)) -> u32 {
                                const u32 rOff = (rowPtr + 4u) - s.ringBase;
                                if (rOff > s.ringBytes || s.ringBytes - rOff < 3u) { s.aborted = true; return 0u; }
                                const u8* rp = s.ringMem + rOff;
                                u32 val = rp[0];
                                const s32 cnt = s32(s8(rp[1]));
                                if (cnt > 0) {
                                    const u32 extra = rp[2];
                                    const u8* offP = resTbl(tbl, (col << 1) & 0xFFFFFFFEu, 2u);
                                    if (!offP) { s.aborted = true; return 0u; }
                                    u16 off16; std::memcpy(&off16, offP, 2);
                                    const u8* runPtr = resTbl(tbl, u32(__builtin_bswap16(off16)) + extra, u32(cnt));
                                    if (!runPtr) { s.aborted = true; return 0u; }
                                    for (s32 k = 0; k < cnt; ++k) {
                                        const u32 b = runPtr[k];
                                        if (s32(b) > s32(s.r5)) {
                                            if (s.r23 == b) val = (val == 0u) ? s.r22 : s.r24;
                                            break;
                                        }
                                        val ^= 0xFFu;
                                    }
                                }
                                return val;
                            };
                            u32 sr3 = s.r3, ss3C = s.s3C, ss38 = s.s38, ss30 = s.s30, ss40 = s.s40;
                            u32 sr7 = s.r7, sr16 = s.r16, sr20 = s.r20;
                            u32 sr18 = ld32be(s.tableMem + u32((s32(ss40 - s.r8) >> 7) - s.minTblIdx) * 4u);
                            u32 sr19 = ld32be(s.tableMem + u32((s32(ss40) >> 7) - s.minTblIdx) * 4u);
                            for (u32 row = s.startRow; row < s.endRow; ++row) {
                                const u32 sr21 = sr18;
                                sr18 = sr19;
                                sr19 = ld32be(s.tableMem + u32((s32(ss40 + s.r8) >> 7) - s.minTblIdx) * 4u);
                                u32 sr28 = ss3C, sr29 = ss38;
                                u32 ss44 = 0u, sr25 = s.r4;
                                while (s32(ss44) < s32(s.sA0)) {
                                    const u32 spOff = ss44 * 4u;
                                    const u32 spS = ld32be(s.spanMem + spOff);
                                    const u32 spE = ld32be(s.spanMem + spOff + 4u) + 1u;
                                    u32 sr26 = ((spS << 7) & 0xFFFFFF80u) - s.r8;
                                    const u32 sr17 = ((spE << 7) & 0xFFFFFF80u) + s.r8;
                                    bool tryFlat = s.fast142;
                                    u32 flatStreak = 0u;
                                    while (s32(sr26) <= s32(sr17)) {
                                        if (tryFlat) {
                                            u32 n = ((sr17 - sr26) >> s.shift142);
                                            if (n > 128u) n = 128u;
                                            if (sr25 && n >= sr25) n = sr25 - 1u;
                                            u32 done = 0u;
                                            if (n >= 4u) {
                                                const u32 bytes = 7u * n - 4u;
                                                const u32 offA = (sr3 + 4u) - s.ringBase;
                                                const u32 offB = (sr28 + 4u) - s.ringBase;
                                                const u32 offD = (sr29 + 4u) - s.ringBase;
                                                const u32 offO = sr7 - s.outBase;
                                                if (offA <= s.ringBytes && s.ringBytes - offA >= bytes &&
                                                    offB <= s.ringBytes && s.ringBytes - offB >= bytes &&
                                                    offD <= s.ringBytes && s.ringBytes - offD >= bytes &&
                                                    offO <= s.outBytes && s.outBytes - offO >= n) [[likely]] {
                                                    const u8* a = s.ringMem + offA;
                                                    const u8* b = s.ringMem + offB;
                                                    const u8* d = s.ringMem + offD;
                                                    u8* dst = s.outMem + offO;
#if defined(__aarch64__) || defined(RL_NX_PC_NEON)
                                                    if (done + 8u <= n && 7u * done + 51u <= bytes) {
                                                        static constexpr u8 kIdx7[16] = {
                                                            0, 7, 14, 21, 28, 35, 42, 62,
                                                            1, 8, 15, 22, 29, 36, 43, 63
                                                        };
                                                        const uint8x16_t idx7 = vld1q_u8(kIdx7);
                                                        const int8x8_t zeroS8 = vdup_n_s8(0);
                                                        uint16x8_t carry = vsetq_lane_u16(u16(sr20), vsetq_lane_u16(u16(sr16), vdupq_n_u16(0), 6), 7);
                                                        while (done + 8u <= n && 7u * done + 51u <= bytes) {
                                                            const u32 k = 7u * done;
                                                            const uint8x16x4_t ta = {{ vld1q_u8(a + k), vld1q_u8(a + k + 16), vld1q_u8(a + k + 32), vld1q_u8(a + k + 35) }};
                                                            const uint8x16x4_t tb = {{ vld1q_u8(b + k), vld1q_u8(b + k + 16), vld1q_u8(b + k + 32), vld1q_u8(b + k + 35) }};
                                                            const uint8x16x4_t td = {{ vld1q_u8(d + k), vld1q_u8(d + k + 16), vld1q_u8(d + k + 32), vld1q_u8(d + k + 35) }};
                                                            const uint8x16_t ga = vqtbl4q_u8(ta, idx7);
                                                            const uint8x16_t gb = vqtbl4q_u8(tb, idx7);
                                                            const uint8x16_t gd = vqtbl4q_u8(td, idx7);
                                                            const uint8x8_t aCnt = vget_high_u8(ga);
                                                            const int8x8_t bCnt = vreinterpret_s8_u8(vget_high_u8(gb));
                                                            const int8x8_t dCnt = vreinterpret_s8_u8(vget_high_u8(gd));
                                                            const uint8x8_t bad = vorr_u8(aCnt, vorr_u8(vcgt_s8(bCnt, zeroS8), vcgt_s8(dCnt, zeroS8)));
                                                            if (vmaxv_u8(bad) != 0u) break;
                                                            const uint8x8_t av = vget_low_u8(ga);
                                                            const uint8x8_t bv = vget_low_u8(gb);
                                                            const uint8x8_t dv = vget_low_u8(gd);
                                                            const uint16x8_t v = vaddq_u16(vaddl_u8(av, dv), vshll_n_u8(bv, 1));
                                                            const uint16x8_t v1 = vextq_u16(carry, v, 7);
                                                            const uint16x8_t v2 = vextq_u16(carry, v, 6);
                                                            const uint16x8_t h = vaddq_u16(vaddq_u16(v2, v), vshlq_n_u16(v1, 1));
                                                            vst1_u8(dst + done, vshrn_n_u16(h, 4));
                                                            carry = v;
                                                            done += 8u;
                                                        }
                                                        sr16 = vgetq_lane_u16(carry, 6);
                                                        sr20 = vgetq_lane_u16(carry, 7);
                                                    }
#endif
                                                    while (done + 4u <= n) {
                                                        const u32 k = 7u * done;
                                                        if ((a[k+1] | a[k+8] | a[k+15] | a[k+22]) == 0u &&
                                                            s8(b[k+1]) <= 0 && s8(b[k+8]) <= 0 && s8(b[k+15]) <= 0 && s8(b[k+22]) <= 0 &&
                                                            s8(d[k+1]) <= 0 && s8(d[k+8]) <= 0 && s8(d[k+15]) <= 0 && s8(d[k+22]) <= 0) [[likely]] {
                                                            const u32 v0 = u32(a[k])    + (u32(b[k])    << 1) + u32(d[k]);
                                                            const u32 v1 = u32(a[k+7])  + (u32(b[k+7])  << 1) + u32(d[k+7]);
                                                            const u32 v2 = u32(a[k+14]) + (u32(b[k+14]) << 1) + u32(d[k+14]);
                                                            const u32 v3 = u32(a[k+21]) + (u32(b[k+21]) << 1) + u32(d[k+21]);
                                                            const u32 o0 = (sr16 + (sr20 << 1) + v0) >> 4;
                                                            const u32 o1 = (sr20 + (v0  << 1) + v1) >> 4;
                                                            const u32 o2 = (v0  + (v1  << 1) + v2) >> 4;
                                                            const u32 o3 = (v1  + (v2  << 1) + v3) >> 4;
                                                            const u32 packed = (o0 & 0xFFu) | ((o1 & 0xFFu) << 8) |
                                                                               ((o2 & 0xFFu) << 16) | ((o3 & 0xFFu) << 24);
                                                            std::memcpy(dst + done, &packed, 4);
                                                            sr16 = v2;
                                                            sr20 = v3;
                                                            done += 4u;
                                                            continue;
                                                        }
                                                        break;
                                                    }
                                                    for (; done < n; ++done) {
                                                        const u32 k = 7u * done;
                                                        const s32 count = s8(a[k+1]);
                                                        u32 value;
                                                        if (count < 0) {
                                                            value = u32(-(count * 256 + a[k+2]));
                                                        } else {
                                                            if (count || s8(b[k+1]) > 0 || s8(d[k+1]) > 0) break;
                                                            value = a[k] + 2u * b[k] + d[k];
                                                        }
                                                        dst[done] = u8((sr16 + 2u * sr20 + value) >> 4);
                                                        sr16 = sr20;
                                                        sr20 = value;
                                                    }
                                                }
                                            }
                                            sr3 += 7u * done;
                                            sr28 += 7u * done;
                                            sr29 += 7u * done;
                                            sr7 += done;
                                            sr25 -= done;
                                            sr26 += s.r8 * done;
                                            tryFlat = done >= 4u || sr25 == 1u;
                                            flatStreak = 0u;
                                        }
                                        const u32 off5 = (sr3 + 5u) - s.ringBase;
                                        if (off5 > s.ringBytes || s.ringBytes - off5 < 2u) { s.aborted = true; return; }
                                        u16 v5u; std::memcpy(&v5u, s.ringMem + off5, 2);
                                        const s32 v5 = s32(s16(__builtin_bswap16(v5u)));
                                        u32 r0;
                                        if (v5 < 0) {
                                            r0 = u32(-v5);
                                            flatStreak = 0u;
                                        } else {
                                            const u32 col = u32(s32(sr26) >> 7);
                                            const u32 v0 = dec(sr3, sr21, col);
                                            const u32 v1 = dec(sr28, sr18, col);
                                            const u32 v2 = dec(sr29, sr19, col);
                                            if (s.aborted) return;
                                            r0 = v0 + ((v1 << 1) & 0xFFFFFFFEu) + v2;
                                            const u32 o28 = (sr28 + 5u) - s.ringBase;
                                            const u32 o29 = (sr29 + 5u) - s.ringBase;
                                            if (s.fast142 && !tryFlat && s.ringMem[off5] == 0u &&
                                                o28 < s.ringBytes && s8(s.ringMem[o28]) <= 0 &&
                                                o29 < s.ringBytes && s8(s.ringMem[o29]) <= 0) {
                                                if (++flatStreak >= 2u) { tryFlat = true; flatStreak = 0u; }
                                            } else {
                                                flatStreak = 0u;
                                            }
                                        }
                                        const u32 oOut = sr7 - s.outBase;
                                        if (oOut >= s.outBytes) { s.aborted = true; return; }
                                        s.outMem[oOut] = u8(s32(sr16 + ((sr20 << 1) & 0xFFFFFFFEu) + r0) >> 4);
                                        ++sr7;
                                        sr16 = sr20;
                                        sr20 = r0;
                                        sr25 -= 1u;
                                        const u32 adv = (sr25 == 0u) ? s.r15 : 1u;
                                        const u32 adv7 = u32(s32(adv) * 7);
                                        sr3 += adv7; sr28 += adv7; sr29 += adv7;
                                        sr26 += s.r8;
                                    }
                                    if (s32(ss44) < s32(s.s4C)) {
                                        if (s32(sr25) <= 0) sr25 += s.r6;
                                        const u32 gap = ld32be(s.spanMem + spOff + 8u) - ld32be(s.spanMem + spOff + 4u) - 1u;
                                        const u32 gsh = (gap << 7) & 0xFFFFFF80u;
                                        const u32 sh = (s.r9 & 0x20u) ? ((s32(gsh) < 0) ? ~0u : 0u) : u32(s32(gsh) >> (s.r9 & 0x1Fu));
                                        u32 skip = sh - 3u;
                                        sr25 -= skip;
                                        if (s32(sr25) <= 0) skip -= s.r6;
                                        const u32 skip7 = u32(s32(skip) * 7);
                                        sr3 += skip7; sr28 += skip7; sr29 += skip7;
                                    }
                                    ss44 += 2u;
                                }
                                ss30 -= 1u;
                                sr3 = ss3C;
                                ss3C = ss38;
                                const u32 rStep = (ss30 == 0u) ? s.s48 : s.r6;
                                ss38 += u32(s32(rStep) * 7);
                                ss40 += s.r8;
                            }
                            s.r16 = sr16; s.r20 = sr20;
                        };
                        ShadowSlice callerSlice{
                            M, spanMem, outMem, tableMem, ringMem, tblSpans, numTblSpans,
                            ringBase, ringBytes, r7, totalOutBytes, minTblIdx,
                            r5, r22, r23, r24, r4, r6, r8, r9, r15, s48, s4C, sA0,
                            fast142, shift142, 0u, mid, s30, r3, s3C, s38, sA4, r7, r16, r20, false
                        };
                        ShadowSlice workerSlice{
                            M, spanMem, outMem, tableMem, ringMem, tblSpans, numTblSpans,
                            ringBase, ringBytes, r7, totalOutBytes, minTblIdx,
                            r5, r22, r23, r24, r4, r6, r8, r9, r15, s48, s4C, sA0,
                            fast142, shift142, mid, numRows, midS30, midR3, midS3C, midS38,
                            sA4 + mid * r8, r7 + mid * rowOutBytes, seedR16, seedR20, false
                        };
                        if (rlnxNativeCore2(runSlice, &workerSlice, runSlice, &callerSlice)) {
                            if (!callerSlice.aborted && !workerSlice.aborted) [[likely]] {
                                c.r[3] = finalR3;
                                return;
                            }
                            // If only worker aborted, finish [mid, numRows) serially below.
                            if (!callerSlice.aborted && workerSlice.aborted) {
                                s30 = midS30; r3 = midR3; s3C = midS3C; s38 = midS38;
                                s40 = sA4 + mid * r8; r7 = r7 + mid * rowOutBytes;
                                r16 = callerSlice.r16; r20 = callerSlice.r20;
                                r18 = rd32Fast(tableArr + u32((s32(s40 - r8) >> 7) << 2));
                                r19 = rd32Fast(tableArr + u32((s32(s40) >> 7) << 2));
                            }
                        }
                    }
                }
            }

            while (s32(s40) <= s32(sA8)) {
                const u32 r21 = r18;
                r18 = r19;
                r19 = rd32Fast(tableArr + u32((s32(s40 + r8) >> 7) << 2));
                u32 r28 = s3C, r29 = s38;
                u32 s44 = 0u, r25 = r4, r14 = r10;
                while (s32(s44) < s32(sA0)) {
                    const u32 spanStart = rd32Fast(r14);
                    const u32 spanEnd = rd32Fast(r14 + 4u) + 1u;
                    u32 r26 = ((spanStart << 7) & 0xFFFFFF80u) - r8;
                    const u32 r17 = ((spanEnd << 7) & 0xFFFFFF80u) + r8;
                    bool tryFlat = fast142;
                    u32 flatStreak = 0; // RL-NX (Stage162): re-enable NEON flat-run after 2 flat scalar pixels
                    while (s32(r26) <= s32(r17)) {
                        if (tryFlat) {
                            // Leave the last pixel before a rewind to the scalar advance.
                            u32 n = ((r17-r26) >> shift142);
                            if (n > 128) n = 128;
                            if (r25 && n >= r25) n = r25-1;
                            // RL-NX (Stage155): Clamp flat-run length to 4 KiB VM page boundaries so
                            // fastReadSpanLeaf/fastWriteSpanLeaf don't fail the whole run on page crossings.
                            if (n >= 4) {
                                auto clamp7 = [](u32 addr, u32 cur) -> u32 {
                                    if (!isVm(addr)) return cur;
                                    const u32 rem = 4096u - (addr & 0xFFFu);
                                    const u32 fit = (rem >= 3u) ? ((rem + 4u) / 7u) : 0u;
                                    return fit < cur ? fit : cur;
                                };
                                n = clamp7(r3 + 4u, n);
                                n = clamp7(r28 + 4u, n);
                                n = clamp7(r29 + 4u, n);
                                if (isVm(r7)) {
                                    const u32 rem = 4096u - (r7 & 0xFFFu);
                                    if (rem < n) n = rem;
                                }
                            }
                            u32 done = 0;
                            if (n >= 4) {
                                const u32 bytes = 7*n-4;
                                const u8* a = fastReadSpanLeaf(r3+4,bytes);
                                const u8* b = fastReadSpanLeaf(r28+4,bytes);
                                const u8* d = fastReadSpanLeaf(r29+4,bytes);
                                u8* dst = fastWriteSpanLeaf(r7,n);
                                if (a && b && d && dst) {
                                    // RL-NX (Stage160/162): 8-pixel AArch64 NEON vqtbl4q_u8 flat-run binomial filter.
                                    // Load 4th vector at +35 (bytes 35..50 -> lanes 62,63) so bound is exact 51B (not 64B),
                                    // and keep `carry` in a NEON register across iterations (zero stack store/reload).
#if defined(__aarch64__) || defined(RL_NX_PC_NEON)
                                    if (done + 8u <= n && 7u * done + 51u <= bytes) {
                                        static constexpr u8 kIdx7[16] = {
                                            0, 7, 14, 21, 28, 35, 42, 62,
                                            1, 8, 15, 22, 29, 36, 43, 63
                                        };
                                        const uint8x16_t idx7 = vld1q_u8(kIdx7);
                                        const int8x8_t zeroS8 = vdup_n_s8(0);
                                        uint16x8_t carry = vsetq_lane_u16(u16(r20), vsetq_lane_u16(u16(r16), vdupq_n_u16(0), 6), 7);
                                        while (done + 8u <= n && 7u * done + 51u <= bytes) {
                                            const u32 k = 7u * done;
                                            const uint8x16x4_t ta = {{ vld1q_u8(a + k), vld1q_u8(a + k + 16), vld1q_u8(a + k + 32), vld1q_u8(a + k + 35) }};
                                            const uint8x16x4_t tb = {{ vld1q_u8(b + k), vld1q_u8(b + k + 16), vld1q_u8(b + k + 32), vld1q_u8(b + k + 35) }};
                                            const uint8x16x4_t td = {{ vld1q_u8(d + k), vld1q_u8(d + k + 16), vld1q_u8(d + k + 32), vld1q_u8(d + k + 35) }};
                                            const uint8x16_t ga = vqtbl4q_u8(ta, idx7);
                                            const uint8x16_t gb = vqtbl4q_u8(tb, idx7);
                                            const uint8x16_t gd = vqtbl4q_u8(td, idx7);
                                            const uint8x8_t aCnt = vget_high_u8(ga);
                                            const int8x8_t bCnt = vreinterpret_s8_u8(vget_high_u8(gb));
                                            const int8x8_t dCnt = vreinterpret_s8_u8(vget_high_u8(gd));
                                            const uint8x8_t bad = vorr_u8(aCnt, vorr_u8(vcgt_s8(bCnt, zeroS8), vcgt_s8(dCnt, zeroS8)));
                                            if (vmaxv_u8(bad) != 0u) break;
                                            const uint8x8_t av = vget_low_u8(ga);
                                            const uint8x8_t bv = vget_low_u8(gb);
                                            const uint8x8_t dv = vget_low_u8(gd);
                                            const uint16x8_t v = vaddq_u16(vaddl_u8(av, dv), vshll_n_u8(bv, 1));
                                            const uint16x8_t v1 = vextq_u16(carry, v, 7);
                                            const uint16x8_t v2 = vextq_u16(carry, v, 6);
                                            const uint16x8_t h = vaddq_u16(vaddq_u16(v2, v), vshlq_n_u16(v1, 1));
                                            vst1_u8(dst + done, vshrn_n_u16(h, 4));
                                            carry = v;
                                            done += 8u;
                                        }
                                        r16 = vgetq_lane_u16(carry, 6);
                                        r20 = vgetq_lane_u16(carry, 7);
                                    }
#endif
                                    // RL-NX (Stage155): 4-pixel unrolled flat-run filter with branchless packed store.
                                    while (done + 4u <= n) {
                                        const u32 k = 7u * done;
                                        if ((a[k+1] | a[k+8] | a[k+15] | a[k+22]) == 0u &&
                                            s8(b[k+1]) <= 0 && s8(b[k+8]) <= 0 && s8(b[k+15]) <= 0 && s8(b[k+22]) <= 0 &&
                                            s8(d[k+1]) <= 0 && s8(d[k+8]) <= 0 && s8(d[k+15]) <= 0 && s8(d[k+22]) <= 0) [[likely]] {
                                            const u32 v0 = u32(a[k])    + (u32(b[k])    << 1) + u32(d[k]);
                                            const u32 v1 = u32(a[k+7])  + (u32(b[k+7])  << 1) + u32(d[k+7]);
                                            const u32 v2 = u32(a[k+14]) + (u32(b[k+14]) << 1) + u32(d[k+14]);
                                            const u32 v3 = u32(a[k+21]) + (u32(b[k+21]) << 1) + u32(d[k+21]);
                                            const u32 o0 = (r16 + (r20 << 1) + v0) >> 4;
                                            const u32 o1 = (r20 + (v0  << 1) + v1) >> 4;
                                            const u32 o2 = (v0  + (v1  << 1) + v2) >> 4;
                                            const u32 o3 = (v1  + (v2  << 1) + v3) >> 4;
                                            const u32 packed = (o0 & 0xFFu) | ((o1 & 0xFFu) << 8) |
                                                               ((o2 & 0xFFu) << 16) | ((o3 & 0xFFu) << 24);
                                            memcpy(dst + done, &packed, 4);
                                            r16 = v2;
                                            r20 = v3;
                                            done += 4u;
                                            continue;
                                        }
                                        break;
                                    }
                                    for (; done<n; ++done) {
                                        const u32 k = 7*done;
                                        const s32 count = s8(a[k+1]);
                                        u32 value;
                                        if (count < 0) {
                                            value = u32(-(count*256 + a[k+2]));
                                        } else {
                                            if (count || s8(b[k+1])>0 || s8(d[k+1])>0) break;
                                            value = a[k] + 2u*b[k] + d[k];
                                        }
                                        dst[done] = u8((r16 + 2u*r20 + value) >> 4);
                                        r16 = r20;
                                        r20 = value;
                                    }
                                }
                            }
                            r3 += 7*done;
                            r28 += 7*done;
                            r29 += 7*done;
                            r7 += done;
                            r25 -= done;
                            r26 += r8*done;
                            flatPixels += done;
                            // Avoid probing every compressed pixel or failed VM span.
                            tryFlat = done >= 4 || r25 == 1;
                            flatStreak = 0;
                        }
                        ++scalarPixels;
                        const s32 v5 = s32(s16(rd16Fast(r3 + 5u)));
                        u32 r0;
                        if (v5 < 0) {
                            r0 = u32(-v5);
                            flatStreak = 0;
                        } else {
                            const u32 col = u32(s32(r26) >> 7);
                            const u32 v0 = decodeRow(r3, r21, col);
                            const u32 v1 = decodeRow(r28, r18, col);
                            const u32 v2 = decodeRow(r29, r19, col);
                            r0 = v0 + ((v1 << 1) & 0xFFFFFFFEu) + v2;
                            // RL-NX (Stage162): Re-arm NEON flat-run after 2 consecutive uncompressed scalar pixels.
                            if (fast142 && !tryFlat && rd8Fast(r3 + 5u) == 0u && s8(rd8Fast(r28 + 5u)) <= 0 && s8(rd8Fast(r29 + 5u)) <= 0) {
                                if (++flatStreak >= 2u) { tryFlat = true; flatStreak = 0; }
                            } else {
                                flatStreak = 0;
                            }
                        }
                        const u32 outByte = u32(s32(r16 + ((r20 << 1) & 0xFFFFFFFEu) + r0) >> 4) & 0xFFu;
                        wr8Fast(r7++, outByte);
                        r16 = r20;
                        r20 = r0;
                        r25 -= 1u;
                        const u32 adv = (r25 == 0u) ? r15 : 1u;
                        const u32 adv7 = u32(s32(adv) * 7);
                        r3 += adv7;
                        r28 += adv7;
                        r29 += adv7;
                        r26 += r8;
                    }
                    if (s32(s44) < s32(s4C)) {
                        if (s32(r25) <= 0) r25 += r6;
                        const u32 gap = rd32Fast(r14 + 8u) - rd32Fast(r14 + 4u) - 1u;
                        const u32 gsh = (gap << 7) & 0xFFFFFF80u;
                        const u32 sh = (r9 & 0x20u) ? ((s32(gsh) < 0) ? ~0u : 0u) : u32(s32(gsh) >> (r9 & 0x1Fu));
                        u32 skip = sh - 3u;
                        r25 -= skip;
                        if (s32(r25) <= 0) skip -= r6;
                        const u32 skip7 = u32(s32(skip) * 7);
                        r3 += skip7;
                        r28 += skip7;
                        r29 += skip7;
                    }
                    r14 += 8u;
                    s44 += 2u;
                }
                s30 -= 1u;
                r3 = s3C;
                s3C = s38;
                const u32 rStep = (s30 == 0u) ? s48 : r6;
                s38 += u32(s32(rStep) * 7);
                s40 += r8;
            }
            s136::note138(s136::ShadowFast,flatPixels);
            s136::note138(s136::ShadowScalar,scalarPixels);
            c.r[3] = r3;
            return;
        }
    }
    f_7FCBED90_orig(c);
}
#endif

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
