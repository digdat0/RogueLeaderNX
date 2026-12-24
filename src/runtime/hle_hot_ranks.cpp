// RL-NX: Stage 48 ranked kernels with original fallbacks and per-address controls.
#include "funcs.h"
#include "runtime.h"
#include "native_span.h"
#include "native_fifo.h"
#include "hw/gx_fifo.h"
#include <array>
#include <atomic>
#include <cmath>
#include <utility>
#include <cstdlib> // RL-NX: Stage 51 explicit fallback fixture options.
#if defined(__aarch64__) || defined(RL_NX_PC_NEON)
#include <arm_neon.h>
#endif
namespace rt {
extern std::atomic<bool> g_hotMaster;
bool hotMasterOn();bool hotFunctionDisabled(u32);
namespace {
std::atomic<bool> groupOn{true};
// RL-NX: Stage 44. Scale the three basis columns and transpose into a 3x4
// matrix. The paired-single lane used for translation multiplies by one.
// RL-NX (Stage160/164): Inline fast-span helpers (avoids out-of-line nativeSpan on MEM1/VM hits).
static inline const u8* fastRankReadM(u8* M, u32 a, u32 n) {
    if (inArenaN(a, n)) [[likely]] return arenaPtrM(M, a);
    const u32 o = a - kVmStart;
    if (o < kVmLen && (o & 0xFFFu) + n <= 0x1000u) [[likely]] {
        if (const u8* pg = g_vmRead[o >> 12]) [[likely]] return pg + (o & 0xFFFu);
    }
    return nativeSpan(a, n, false);
}
static inline u8* fastRankWriteM(u8* M, u32 a, u32 n) {
    if (inArenaN(a, n)) [[likely]] return arenaPtrM(M, a);
    const u32 o = a - kVmStart;
    if (o < kVmLen && (o & 0xFFFu) + n <= 0x1000u) [[likely]] {
        if (u8* pg = g_vmWrite[o >> 12]) [[likely]] return pg + (o & 0xFFFu);
    }
    return nativeSpan(a, n, true);
}
// RL-NX (Stage164): Single read+write identity span check (in MEM1, read==write is guaranteed; in VM, check g_vmWrite==g_vmRead).
static inline u8* fastRankRwM(u8* M, u32 a, u32 n) {
    if (inArenaN(a, n)) [[likely]] return arenaPtrM(M, a);
    const u32 o = a - kVmStart;
    if (o < kVmLen && (o & 0xFFFu) + n <= 0x1000u) [[likely]] {
        u8* pg = g_vmWrite[o >> 12];
        if (pg && pg == g_vmRead[o >> 12]) [[likely]] return pg + (o & 0xFFFu);
    }
    u8* w = nativeSpan(a, n, true);
    return (w && w == nativeSpan(a, n, false)) ? w : nullptr;
}
static inline const u8* fastRankRead(u32 a, u32 n) { return fastRankReadM(memBase(), a, n); }
static inline u8* fastRankWrite(u32 a, u32 n) { return fastRankWriteM(memBase(), a, n); }
bool scaledObjectMatrix(Ctx& c) {
    if (g_trace || RT_WATCHING() || c.gqr[0] || (g_irqPending && !g_oracleIo)) return false;
    const u8* source = fastRankRead(c.r[3], 68);
    u8* dest = fastRankWrite(c.r[4], 48);
    if (!source || !dest || nativeOverlap(source, 68, dest, 48)) return false;
#if (defined(__aarch64__) || defined(RL_NX_PC_NEON)) && !defined(RL_NX_ORACLE)
    // RL-NX (Stage160): Full NEON vrev32q_u8 load + vmulq_n_f32 + 3x4 transpose + vrev32q_u8 store.
    const float scale = bflt(ld32be(source + 64));
    if (!std::isfinite(scale)) return false;
    const float32x4_t q0 = vreinterpretq_f32_u8(vrev32q_u8(vld1q_u8(source + 0)));   // v0, v1, v2, v3
    const float32x4_t q1 = vreinterpretq_f32_u8(vrev32q_u8(vld1q_u8(source + 16)));  // v4, v5, v6, v7
    const float32x4_t q2 = vreinterpretq_f32_u8(vrev32q_u8(vld1q_u8(source + 32)));  // v8, v9, v10, v11
    const float32x4_t s0 = vmulq_n_f32(q0, scale);
    const float32x4_t s1 = vmulq_n_f32(q1, scale);
    const float32x4_t sc2 = {scale, 1.0f, 1.0f, 1.0f};
    const float32x4_t s2 = vmulq_f32(q2, sc2);
    // Transpose 4x3 columns (v0..2, v3..5, v6..8, v9..11) into 3x4 rows:
    // row0 = {v0, v3, v6, v9}, row1 = {v1, v4, v7, v10}, row2 = {v2, v5, v8, v11}
    const float32x4_t row0 = {vgetq_lane_f32(s0, 0), vgetq_lane_f32(s0, 3), vgetq_lane_f32(s1, 2), vgetq_lane_f32(s2, 1)};
    const float32x4_t row1 = {vgetq_lane_f32(s0, 1), vgetq_lane_f32(s1, 0), vgetq_lane_f32(s1, 3), vgetq_lane_f32(s2, 2)};
    const float32x4_t row2 = {vgetq_lane_f32(s0, 2), vgetq_lane_f32(s1, 1), vgetq_lane_f32(s2, 0), vgetq_lane_f32(s2, 3)};
    vst1q_u8(dest + 0,  vrev32q_u8(vreinterpretq_u8_f32(row0)));
    vst1q_u8(dest + 16, vrev32q_u8(vreinterpretq_u8_f32(row1)));
    vst1q_u8(dest + 32, vrev32q_u8(vreinterpretq_u8_f32(row2)));
    c.r[3] = c.r[4];
    c.f[1] = double(vgetq_lane_f32(s0, 2)); c.ps1[1] = double(vgetq_lane_f32(s0, 3));
    c.f[2] = double(vgetq_lane_f32(s1, 0)); c.ps1[2] = double(vgetq_lane_f32(s1, 1));
    return true;
#else
    std::array<float,12> values;
    const float scale=bflt(ld32be(source+64));
    for(unsigned i=0;i<12;++i)values[i]=bflt(ld32be(source+4*i));
    // RL-NX: Two NaN operands can select different payloads after host vectorization.
    if(!std::isfinite(scale)) return false;
    for(float value:values)if(!std::isfinite(value)) return false;
    for(unsigned i=0;i<9;++i)values[i]=values[i]*scale;
    values[9]=values[9]*1.0f; // RL-NX: ps_mul preserves this lane's arithmetic semantics.
    constexpr unsigned order[]={0,3,6,9,1,4,7,10,2,5,8,11};
    for(unsigned i=0;i<12;++i)st32be(dest+4*i,fbits(values[order[i]]));
    c.r[3]=c.r[4];
    c.f[1]=s2d(fbits(values[2]));c.ps1[1]=s2d(fbits(values[3]));
    c.f[2]=s2d(fbits(values[4]));c.ps1[2]=s2d(fbits(values[5]));
    return true;
#endif
}

// RL-NX: Stage 48/164. Move a resident indexed node to the list head. Resolve
// every touched link before the first store, retaining the original write order.
bool moveListNodeToHead(Ctx& c) {
    if(g_trace || RT_WATCHING() || (g_irqPending && !g_oracleIo))return false;
    u8* const M = memBase();
    const u32 listAddress=c.r[3];
    u8* list=fastRankRwM(M,listAddress,24);
    if(!list)return false;
    const u32 nodeAddress=ld32be(list+20)+16*c.r[4],headAddress=ld32be(list+12);
    if(nodeAddress==headAddress){c.r[4]=nodeAddress;return true;}
    u8* node=fastRankRwM(M,nodeAddress,8);
    if(!node || nativeOverlap(list,24,node,8))return false;
    const u32 previousAddress=ld32be(node),nextAddress=ld32be(node+4);
    const std::array<u32,3> addresses={previousAddress,nextAddress,headAddress};
    std::array<u8*,3> links{};
    for(unsigned i=0;i<3;++i)if(addresses[i]) {
        links[i]=fastRankRwM(M,addresses[i],8);
        if(!links[i] ||
           nativeOverlap(links[i],8,list,24) || nativeOverlap(links[i],8,node,8))return false;
        for(unsigned j=0;j<i;++j)if(links[j] && links[j]!=links[i] && nativeOverlap(links[i],8,links[j],8))return false;
    }
    u32 tail=ld32be(list+16);
    if(nodeAddress==tail){tail=previousAddress;st32be(list+16,tail);}
    if(links[0])st32be(links[0]+4,nextAddress);
    if(links[1])st32be(links[1],previousAddress);
    // RL-NX: The count decrement/increment pair has no intervening observer.
    if(links[2])st32be(links[2],nodeAddress);
    if(!tail)st32be(list+16,nodeAddress);
    st32be(node+4,headAddress);st32be(node,0);st32be(list+12,nodeAddress);
    c.r[4]=headAddress;
    return true;
}

// RL-NX: Stage 48 candidates. Explicit packets preserve all BP/XF byte order.
bool setAmbientColor(Ctx& c) {
    if(g_trace || RT_WATCHING() || (g_irqPending && !g_oracleIo) || !gxNativeFifoReady())return false;
    const u32 selector=c.r[3];
    if(selector>5)return true;
    const u8* root=nativeSpan(0x80095b60,4,false);
    const u8* color=nativeSpan(c.r[4],4,false);
    if(!root || !color)return false;
    const u32 address=ld32be(root),channel=selector&1u;
    u8* state=nativeSpan(address,176,true);
    const u8* readable=nativeSpan(address,176,false);
    if(!state || state!=readable || nativeOverlap(state,176,root,4))return false;
    const u32 original=ld32be(state+168+4*channel);
    const u32 rgb=(u32(color[0])<<24)|(u32(color[1])<<16)|(u32(color[2])<<8);
    u32 value=rgb|color[3];
    if(selector<2)value=rgb|(original&255u);
    else if(selector<4)value=(original&0xffffff00u)|color[3];
    native_fifo::Packet<9> packet;packet.xf(1,0x100a+channel);packet.word(value);
    gxNativeFifoAppend(packet.bytes.data(),packet.length);
    state[2]=0;state[3]=0;st32be(state+168+4*channel,value);
    c.r[3]=address+4*channel;c.r[4]=address;
    return true;
}

bool setTevColor(Ctx& c) {
    if(g_trace || RT_WATCHING() || (g_irqPending && !g_oracleIo) || !gxNativeFifoReady())return false;
    const u8* root=nativeSpan(0x80095b60,4,false);
    const u8* color=nativeSpan(c.r[4],4,false);
    if(!root || !color)return false;
    const u32 address=ld32be(root);
    u8* dirty=nativeSpan(address+2,2,true);
    if(!dirty || nativeOverlap(dirty,2,root,4))return false;
    const u32 low=((224u+2*c.r[3])<<24)|(u32(color[3])<<12)|color[0];
    const u32 high=((225u+2*c.r[3])<<24)|(u32(color[1])<<12)|color[2];
    native_fifo::Packet<20> packet;
    packet.byte(0x61);packet.word(low);
    for(unsigned i=0;i<3;++i){packet.byte(0x61);packet.word(high);}
    gxNativeFifoAppend(packet.bytes.data(),packet.length);
    dirty[0]=0;dirty[1]=1;c.r[3]=address;c.r[4]=0xcc010000u;
    return true;
}

// RL-NX: Stage 48 candidate. Any supplied tag matching a resident object tag
// succeeds. Both arrays are read-only, so NEON can compare four tags together.
bool objectTagMatch(Ctx& c) {
    if(g_trace || RT_WATCHING() || (g_irqPending && !g_oracleIo))return false;
    const s32 requested=s32(c.r[5]);
    if(requested<=0){c.r[3]=0;return true;}
    if(requested>4096)return false;
    const u8* object=nativeSpan(c.r[3],122,false);
    if(!object)return false;
    const unsigned memberCount=object[121];
    const u8* members=memberCount?nativeSpan(c.r[3]+72,memberCount*4,false):nullptr;
    const u8* input=nativeSpan(c.r[4],u32(requested)*4,false);
    if((memberCount && !members) || !input)return false;
    u32 result=0,returnPointer=c.r[4]+4*u32(requested);
    for(unsigned item=0;item<unsigned(requested);++item){
        if((g_irqPending && !g_oracleIo))return false;
        bool found=false;unsigned remaining=memberCount;
#if defined(__aarch64__) || defined(RL_NX_PC_NEON)
        u32 raw;std::memcpy(&raw,input+4*item,4);
        const auto value=vdupq_n_u32(raw);
        while(remaining>=4){
            if((g_irqPending && !g_oracleIo))return false;
            remaining-=4;
            const auto block=vld1q_u32(reinterpret_cast<const u32*>(members+4*remaining));
            if(vmaxvq_u32(vceqq_u32(block,value))){found=true;break;}
        }
#endif
        for(;remaining && !found;--remaining){
            if((g_irqPending && !g_oracleIo))return false;
            found=ld32be(members+4*(remaining-1))==ld32be(input+4*item);
        }
        if(found){result=1;returnPointer=c.r[4]+4*item;break;}
    }
    if((g_irqPending && !g_oracleIo))return false;
    c.ca=memberCount!=0;c.r[3]=result;c.r[4]=returnPointer;
    return true;
}

// RL-NX: Stage 48 candidate. GXBegin can submit its three-byte primitive
// header directly when both SDK dirty-state paths are already clean.
// RL-NX (Stage150): why GXBegin (80033130) declines, cumulative (game thread only, relaxed load+store).
// 0 calls, 1 trace/watch/irq, 2 FIFO not ready, 3 stack/spans, 4 dirty state[0], 5 dirty state[+1264].
std::atomic<u64> s_beginWhy[6];
inline bool beginWhy(unsigned k){s_beginWhy[k].store(s_beginWhy[k].load(std::memory_order_relaxed)+1,std::memory_order_relaxed);return false;}
bool beginPrimitiveClean(Ctx& c) {
    beginWhy(0);  // RL-NX (Stage150)
    if(g_trace || RT_WATCHING() || (g_irqPending && !g_oracleIo))return beginWhy(1);
    if(!gxNativeFifoReady())return beginWhy(2);
    if(c.r[1]<0x80000028u || c.r[1]>0x8ffffff8u)return beginWhy(3);
    const u8* root=nativeSpan(0x80095b60,4,false);
    u8* frame=nativeSpan(c.r[1]-40,48,true);
    if(!root || !frame || nativeOverlap(root,4,frame,48))return beginWhy(3);
    const u8* state=nativeSpan(ld32be(root),0x4f4,false);
    if(!state || nativeOverlap(state,0x4f4,frame,48))return beginWhy(3);
    if(ld32be(state) || ld32be(state+1264)) [[unlikely]] {
        // RL-NX (Stage151): dirty GX state. Mirror f_80033130_orig: build its 40-byte frame, call the same
        // flush helpers in the same order (each bit re-read after the previous call), clear state+0x4F0,
        // run the state[0] helper, then append the primitive header. Counters 4/5 now count dirty calls taken here.
        if(ld32be(state))beginWhy(4);
        if(ld32be(state+1264))beginWhy(5);
        u8* const M=memBase();
        const u32 sp=c.r[1],a3=c.r[3],a4=c.r[4],a5=c.r[5];
        st32be(frame+44,c.lr);st32be(frame,sp);
        st32be(frame+0x24,c.r[31]);st32be(frame+0x20,c.r[30]);st32be(frame+0x1c,c.r[29]);
        const u32 r1=sp-40;c.r[1]=r1;
        const u32 r6=rd32S(M,0x80095b60u);
        if(rd32(M,r6+0x4f0u)){
            if(rd32(M,r6+0x4f0u)&1u){c.lr=0x80033170u;c.r[1]=r1;(void)f_80035A40_reg(c,c.r[4],c.r[5]);}
            if(rd32(M,rd32S(M,0x80095b60u)+0x4f0u)&2u){c.lr=0x80033184u;(void)f_800361D4_reg(c,c.r[5]);}
            if(rd32(M,rd32S(M,0x80095b60u)+0x4f0u)&4u){c.lr=0x80033198u;(void)f_80033438_reg(c);}
            if(rd32(M,rd32S(M,0x80095b60u)+0x4f0u)&8u){c.lr=0x800331acu;c.r[1]=r1;(void)f_8003218C_reg(c);}
            {const u32 r3=rd32S(M,0x80095b60u);
             if(rd32(M,r3+0x4f0u)&16u){c.lr=0x800331c0u;c.r[3]=r3;c.r[6]=r6;f_8003269C(c);}}
            wr32P(M,rd32S(M,0x80095b60u)+0x4f0u,0);
        }
        if(rd32(M,rd32S(M,0x80095b60u))){c.lr=0x800331e0u;(void)f_8003320C_reg(c);}
        native_fifo::Packet<3> packet;packet.byte(a4|a3);packet.half(a5);
        gxNativeFifoAppend(packet.bytes.data(),packet.length);
        c.lr=rd32S(M,r1+0x2cu);
        c.r[31]=rd32S(M,r1+0x24u);c.r[30]=rd32S(M,r1+0x20u);c.r[29]=rd32S(M,r1+0x1cu);
        c.r[1]=sp;c.r[3]=0xcc010000u;
        return true;
    }
    native_fifo::Packet<3> packet;packet.byte(c.r[3]|c.r[4]);packet.half(c.r[5]);
    st32be(frame+44,c.lr);
    gxNativeFifoAppend(packet.bytes.data(),packet.length);
    c.r[3]=0xcc010000u;
    return true;
}

// RL-NX: Stage 48 candidate. Resolve a generation handle before composing the
// scaled matrix and cached-position wrappers. Each child retains its own switch.
bool handleCachedPosition(Ctx& c) {
    if(g_trace || RT_WATCHING() || c.gqr[0] || (g_irqPending && !g_oracleIo))return false;
    const u32 sp=c.r[1],handle=c.r[4],outputAddress=c.r[5];
    if(sp<0x80000078u || sp>0x8ffffff8u || !handle)return false;
    u8* stack=nativeSpan(sp-120,128,true);
    const u8* source=nativeSpan(c.r[3],68,false);
    const u8* globals=nativeSpan(0x7fdecef4u,8,false);
    if(!stack || !source || !globals)return false;
    const u32 offset=4*(handle&0xfffu);
    __builtin_prefetch(memBase()+ld32be(globals)+offset,0,3); // RL-NX (Stage168): read below, after the generation test
    const u8* generation=nativeSpan(ld32be(globals+4)+offset,4,false);
    if(!generation || ld32be(generation)!=(handle>>12))return false;
    const u8* slot=nativeSpan(ld32be(globals)+offset,4,false);
    if(!slot)return false;
    const u32 objectAddress=ld32be(slot);
    const u8* object=nativeSpan(objectAddress,530,false);
    if(!object || !object[529])return false;
    u8* output=outputAddress?nativeSpan(outputAddress,16,true):nullptr;
    if(outputAddress && !output)return false;
    for(const auto operand:std::array<std::pair<const u8*,u32>,5>{{{source,68},{globals,8},{generation,4},{slot,4},{object,530}}})
        if(nativeOverlap(stack,128,operand.first,operand.second) ||
           (output && nativeOverlap(output,16,operand.first,operand.second)))return false;
    if(output && nativeOverlap(output,16,stack,128))return false;
    // RL-NX: Preflight the complete resident child frames before any guest write.
    st32be(stack+124,c.lr);st32be(stack+40,sp);
    st32be(stack+112,c.r[30]);st32be(stack+116,c.r[31]);
    c.r[1]=sp-80;c.r[4]=sp-56;c.lr=0x7fc128acu;
    hle_ScaledMatrixHot(c);
    c.r[3]=sp-56;c.r[4]=objectAddress;c.r[5]=outputAddress;c.lr=0x7fc128bcu;
    hle_CachedPositionHot(c);
    c.r[30]=ld32be(stack+112);c.r[31]=ld32be(stack+116);
    c.lr=ld32be(stack+124);c.r[1]=sp;
    return true;
}
// RL-NX: Stage 50 candidate. Derive the S/T scale BP words from the texture
// object's cached dimensions and format while retaining SDK state and XER carry.
bool textureCoordinateScale(Ctx& c) {
    if(g_trace || RT_WATCHING() || (g_irqPending && !g_oracleIo) || !gxNativeFifoReady())return false;
    const u32 texture=c.r[3],coordinate=c.r[4];
    if(texture>=8 || coordinate>=8)return false;
    const u8* root=nativeSpan(0x80095b60,4,false);
    if(!root)return false;
    const u32 address=ld32be(root);
    u8* state=nativeSpan(address,0x4f4,true);
    if(!state || state!=nativeSpan(address,0x4f4,false) || nativeOverlap(state,0x4f4,root,4))return false;
    const u32 dimensions=ld32be(state+1116+4*texture),format=ld32be(state+1148+4*texture);
    const u32 offset=4*coordinate;
    u32 scaleS=(ld32be(state+184+offset)&0xffff0000u)|(dimensions&0x3ffu);
    u32 scaleT=(ld32be(state+216+offset)&0xffff0000u)|((dimensions>>10)&0x3ffu);
    scaleS=(scaleS&0xfffeffffu)|((format&3u)==1?0x10000u:0);
    scaleT=(scaleT&0xfffeffffu)|(((format>>2)&3u)==1?0x10000u:0);
    native_fifo::Packet<10> packet;packet.byte(0x61);packet.word(scaleS);packet.byte(0x61);packet.word(scaleT);
    st32be(state+184+offset,scaleS);st32be(state+216+offset,scaleT);
    gxNativeFifoAppend(packet.bytes.data(),packet.length);
    state[2]=0;state[3]=1;c.ca=(format&3u)<=1;c.r[3]=1;c.r[4]=address+offset;
    return true;
}

// RL-NX: Stage 50 candidate. The object's position accessor composes the
// existing handle-position wrapper after preflighting its complete cached path.
bool objectPositionAccessor(Ctx& c) {
    if(g_trace || RT_WATCHING() || (g_irqPending && !g_oracleIo))return false;
    const u32 sp=c.r[1],sourceAddress=c.r[3];
    if(sp<0x80000080u || sp>0x8ffffff8u)return false;
    u8* stack=nativeSpan(sp-128,136,true);
    const u8* source=nativeSpan(sourceAddress,204,false);
    if(!stack || !source || nativeOverlap(stack,136,source,204))return false;
    const u32 handle=ld32be(source+200);
    if(handle){
        const u8* globals=nativeSpan(0x7fdecef4u,8,false);
        if(!globals || nativeOverlap(stack,136,globals,8))return false;
        const u32 offset=4*(handle&0xfffu);
        const u8* generation=nativeSpan(ld32be(globals+4)+offset,4,false);
        const u8* slot=nativeSpan(ld32be(globals)+offset,4,false);
        if(slot){ // RL-NX (Stage168): the object's valid flag and cached position miss together, not one after the other
            const u32 object=ld32be(slot);
            __builtin_prefetch(memBase()+object+529u,0,3);
            __builtin_prefetch(memBase()+object+440u,0,3);
        }
        if(!generation || !slot || ld32be(generation)!=(handle>>12) ||
           nativeOverlap(stack,136,generation,4) || nativeOverlap(stack,136,slot,4))return false;
        const u8* object=nativeSpan(ld32be(slot),530,false);
        if(!object || !object[529] || nativeOverlap(stack,136,object,530))return false;
    }
    st32be(stack+132,c.lr);st32be(stack+120,sp);
    c.r[1]=sp-8;c.r[4]=handle;
    if(handle){c.r[3]=sourceAddress+132;c.r[5]=0;c.lr=0x7fc0e204u;hle_HandlePositionHot(c);}
    else c.r[3]=0;
    c.r[1]=sp;c.lr=ld32be(stack+132);
    return true;
}

// RL-NX: Stage 53 candidate. Update resident VCD fields and the SDK's shared
// normal/NBT encoding. Read the actual jump-table target instead of assuming
// the selector table is immutable. Unknown targets keep the original dispatch.
bool vertexDescriptor(Ctx& c) {
    if(g_trace || RT_WATCHING() || (g_irqPending && !g_oracleIo))return false;
    const u32 selector=c.r[3],value=c.r[4];
    const u8* root=nativeSpan(0x80095b60,4,false);
    if(!root)return false;
    const u32 address=ld32be(root);
    u8* state=nativeSpan(address,0x4f4,true);
    if(!state || state!=nativeSpan(address,0x4f4,false) || nativeOverlap(state,0x4f4,root,4))return false;
    u32 target=0x80032130u;
    if(selector<=25){
        const u8* slot=nativeSpan(0x800664e0u+4*selector,4,false);
        if(!slot || nativeOverlap(slot,4,state,0x4f4))return false;
        target=ld32be(slot);
    }
    struct Field {u32 target;unsigned offset,shift,width;bool returnsField;};
    // RL-NX (Stage158): static constexpr eliminates 320B stack memmove on every GXSetVtxDesc call.
    static constexpr Field fields[]={
        {0x80031e74,20,0,1,false},{0x80031e8c,20,1,1,true},
        {0x80031eac,20,2,1,true},{0x80031ecc,20,3,1,true},
        {0x80031eec,20,4,1,true},{0x80031f0c,20,5,1,true},
        {0x80031f2c,20,6,1,true},{0x80031f4c,20,7,1,true},
        {0x80031f6c,20,8,1,true},{0x80031f8c,20,9,2,true},
        {0x80031ffc,20,13,2,true},{0x8003201c,20,15,2,true},
        {0x8003203c,24,0,2,false},{0x80032054,24,2,2,true},
        {0x80032074,24,4,2,true},{0x80032094,24,6,2,true},
        {0x800320b4,24,8,2,true},{0x800320d4,24,10,2,true},
        {0x800320f4,24,12,2,true},{0x80032114,24,14,2,true}
    };
    const Field* field=nullptr;
    if (selector < 10u && fields[selector].target == target) field = &fields[selector];
    else if (selector >= 11u && selector <= 20u && fields[selector - 1u].target == target) field = &fields[selector - 1u];
    else { for(const auto& entry:fields)if(entry.target==target){field=&entry;break;} }
    const bool flag=target==0x80031facu || target==0x80031fd4u;
    if(!field && !flag && target!=0x80032130u)return false;
    u32 low=ld32be(state+20),high=ld32be(state+24),normal=ld32be(state+1048),returned=value;
    u8 normalFlag=state[1052],nbtFlag=state[1053];
    if(field){
        const u32 mask=((1u<<field->width)-1u)<<field->shift;
        u32& word=field->offset==20?low:high;word=(word&~mask)|(value<<field->shift);
        if(field->returnsField)returned=address+field->offset;
    }else if(flag){
        (target==0x80031facu?normalFlag:nbtFlag)=value!=0;
        if(value)normal=value;
    }
    low&=~0x1800u;
    if(normalFlag || nbtFlag){low|=normal<<11;returned=address+20;}
    // RL-NX: All operands are disjoint resident RAM and no callback observes
    // intermediate field writes, so retain only their final SDK values.
    st32be(state+20,low);if(field && field->offset==24)st32be(state+24,high);
    if(flag){state[1052]=normalFlag;state[1053]=nbtFlag;if(value)st32be(state+1048,normal);c.ca=value!=0;}
    st32be(state+1264,ld32be(state+1264)|8u);
    c.r[3]=address;c.r[4]=returned;
    return true;
}

// RL-NX: Stage 53 candidate. Pack the three resident VAT words directly,
// retaining the SDK's sequential masks even for nonstandard argument bits.
bool vertexAttributeFormat(Ctx& c) {
    if(g_trace || RT_WATCHING() || (g_irqPending && !g_oracleIo) || c.r[3]>=8)return false;
    const u32 format=c.r[3],attribute=c.r[4],count=c.r[5],type=c.r[6],fraction=c.r[7];
    const u8* root=nativeSpan(0x80095b60,4,false);if(!root)return false;
    const u32 address=ld32be(root);u8* state=nativeSpan(address,0x4f4,true);
    if(!state || state!=nativeSpan(address,0x4f4,false) || nativeOverlap(state,0x4f4,root,4))return false;
    u32 target=0x80032668u;
    if(attribute-9u<=16){
        const u8* slot=nativeSpan(0x80066548u+4*(attribute-9u),4,false);
        if(!slot || nativeOverlap(slot,4,state,0x4f4))return false;target=ld32be(slot);
    }
    struct Fields {u32 target;unsigned word,countShift,typeShift,fractionWord,fractionShift;bool fraction;};
    // RL-NX (Stage158): static constexpr eliminates 264B stack memmove on every GXSetVtxAttrFmt call.
    static constexpr Fields fields[]={
        {0x8003237c,0,0,1,0,4,true},{0x8003241c,0,13,14,0,0,false},
        {0x80032448,0,17,18,0,0,false},{0x80032474,0,21,22,0,25,true},
        {0x800324b4,1,0,1,1,4,true},{0x800324f0,1,9,10,1,13,true},
        {0x80032530,1,18,19,1,22,true},{0x80032570,1,27,28,2,0,true},
        {0x800325b0,2,5,6,2,9,true},{0x800325f0,2,14,15,2,18,true},
        {0x80032630,2,23,24,2,27,true}
    };
    const Fields* field=nullptr;
    if (attribute == 9u && fields[0].target == target) field = &fields[0];
    else if (attribute >= 11u && attribute <= 20u && fields[attribute - 10u].target == target) field = &fields[attribute - 10u];
    else { for(const auto& entry:fields)if(entry.target==target){field=&entry;break;} }
    const bool normal=target==0x800323b8u;
    if(!field && !normal && target!=0x80032668u)return false;
    std::array<u32,3> words;for(unsigned i=0;i<3;++i)words[i]=ld32be(state+28+32*i+4*format);
    auto insert=[&](unsigned word,unsigned shift,unsigned width,u32 bits){
        words[word]=(words[word]&~(((1u<<width)-1u)<<shift))|(bits<<shift);
    };
    if(normal){
        insert(0,10,3,type);
        if(count==2){insert(0,9,1,1);words[0]|=0x80000000u;}
        else {insert(0,9,1,count);words[0]&=0x7fffffffu;}
    }else if(field){
        insert(field->word,field->countShift,1,count);
        insert(field->word,field->typeShift,3,type);
        if(field->fraction)insert(field->fractionWord,field->fractionShift,5,fraction&255u);
    }
    for(unsigned i=0;i<3;++i)st32be(state+28+32*i+4*format,words[i]);
    const u32 oldFormats=state[1262];
    st32be(state+1264,ld32be(state+1264)|16u);state[1262]=u8(oldFormats|(1u<<format));
    c.r[3]=oldFormats;c.r[4]=address;
    return true;
}

// RL-NX: Stage 53 candidate. Pack one odd/even TEV order half while retaining
// the cached texture-map argument, raster lookup, BP packet and SDK dirtiness.
bool tevOrder(Ctx& c) {
    if(g_trace || RT_WATCHING() || (g_irqPending && !g_oracleIo) || c.r[3]>=16 || !gxNativeFifoReady())return false;
    const u32 stage=c.r[3],coordinate=c.r[4],map=c.r[5],channel=c.r[6];
    const u8* root=nativeSpan(0x80095b60,4,false);if(!root)return false;
    const u32 address=ld32be(root);u8* state=nativeSpan(address,0x4f4,true);
    if(!state || state!=nativeSpan(address,0x4f4,false) || nativeOverlap(state,0x4f4,root,4))return false;
    u32 raster=7;
    if(channel!=255){
        const u8* slot=nativeSpan(0x80066b58u+4*channel,4,false);
        if(!slot || nativeOverlap(slot,4,state,0x4f4))return false;raster=ld32be(slot);
    }
    const u32 mapValue=map&~0x100u,texture=mapValue<8?mapValue:0;
    const u32 coord=s32(coordinate)<8?coordinate:0;
    const unsigned offset=256+4*(stage/2),shift=(stage&1)?12:0;
    u32 word=ld32be(state+offset);
    word=(word&~(7u<<shift))|(texture<<shift);
    word=(word&~(7u<<(shift+3)))|(coord<<(shift+3));
    word=(word&~(7u<<(shift+7)))|(raster<<(shift+7));
    const u32 enabled=map!=255 && !(map&0x100u);
    word=(word&~(1u<<(shift+6)))|(enabled<<(shift+6));
    native_fifo::Packet<5> packet;packet.byte(0x61);packet.word(word);
    st32be(state+1180+4*stage,map);st32be(state+offset,word);
    gxNativeFifoAppend(packet.bytes.data(),packet.length);
    state[2]=0;state[3]=1;st32be(state+1264,ld32be(state+1264)|1u);
    c.ca=0;c.r[3]=address;c.r[4]=word;
    return true;
}

// RL-NX: Stage 53 candidate. Emit texgen/post-matrix XF words, update the
// selected SDK matrix-index field, then call the existing switched sync hook.
bool textureCoordinateGenerator(Ctx& c) {
    if(g_trace || RT_WATCHING() || (g_irqPending && !g_oracleIo) || c.r[3]>=8 || !gxNativeFifoReady())return false;
    const u32 sp=c.r[1],coordinate=c.r[3],function=c.r[4],source=c.r[5],matrix=c.r[6];
    if(sp<0x80000008u || sp>0x8ffffff8u)return false;
    u8* frame=nativeSpan(sp-8,16,true);const u8* root=nativeSpan(0x80095b60,4,false);
    if(!frame || !root || nativeOverlap(frame,16,root,4))return false;
    const u32 address=ld32be(root);u8* state=nativeSpan(address,136,true);
    if(!state || state!=nativeSpan(address,136,false) || nativeOverlap(frame,16,state,136) || nativeOverlap(root,4,state,136))return false;
    auto tableTarget=[&](u32 slot,u32& target){
        const u8* word=nativeSpan(slot,4,false);
        if(!word || nativeOverlap(word,4,frame,16) || nativeOverlap(word,4,state,136))return false;
        target=ld32be(word);return true;
    };
    u32 row=5,normal=0;
    if(source<=20){
        u32 target;if(!tableTarget(0x800665a8u+4*source,target))return false;
        switch(target){
        case 0x8003280c:row=0;normal=1;break;case 0x80032818:row=1;normal=1;break;
        case 0x80032824:row=3;normal=1;break;case 0x80032830:row=4;normal=1;break;
        case 0x8003283c:case 0x80032844:row=2;break;case 0x8003284c:row=5;break;
        case 0x80032854:row=6;break;case 0x8003285c:row=7;break;case 0x80032864:row=8;break;
        case 0x8003286c:row=9;break;case 0x80032874:row=10;break;case 0x8003287c:row=11;break;
        case 0x80032884:row=12;break;case 0x80032888:break;default:return false;
        }
    }
    u32 config=0;
    if(function==0 || function==1)config=(normal<<2)|(row<<7)|(function==0?2u:0u);
    else if(s32(function)>=2 && s32(function)<10){
        config=(normal<<2)|0x10u|(row<<7);
        config=(config&~0x7000u)|((source-12u)<<12);
        config=(config&~0x38000u)|((function-2u)<<15);
    }else if(function==10)config=(normal<<2)|(source==19?0x20u:0x30u)|0x100u;
    const u32 post=((c.r[8]-64u)&~0x100u)|((c.r[7]&255u)<<8);
    unsigned offset=132,shift=18;
    if(coordinate<=6){
        u32 target;if(!tableTarget(0x8006658cu+4*coordinate,target))return false;
        switch(target){
        case 0x80032998:offset=128;shift=6;break;case 0x800329b8:offset=128;shift=12;break;
        case 0x800329d8:offset=128;shift=18;break;case 0x800329f8:offset=128;shift=24;break;
        case 0x80032a18:shift=0;break;case 0x80032a30:shift=6;break;
        case 0x80032a50:shift=12;break;default:return false;
        }
    }
    const u32 indices=(ld32be(state+offset)&~(63u<<shift))|(matrix<<shift);
    native_fifo::Packet<18> packet;packet.xf(1,0x1040+coordinate);packet.word(config);packet.xf(1,0x1050+coordinate);packet.word(post);
    st32be(frame+12,c.lr);st32be(frame,sp);c.r[1]=sp-8;
    gxNativeFifoAppend(packet.bytes.data(),packet.length);st32be(state+offset,indices);
    c.r[3]=coordinate+1;c.lr=0x80032a94;f_80037BDC(c);
    c.r[1]=sp;c.lr=ld32be(frame+12);
    return true;
}

// RL-NX: Stage 56/164. Sample constant, full-float and packed cubic
// animation records. Searching is read-only, so any pending loop IRQ can use
// the original entry before a guest write. The private conversion frame is dead.
bool animationCurve(Ctx& c) {
    if(g_trace || RT_WATCHING() || (g_irqPending && !g_oracleIo))return false;
    const u32 sp=c.r[1],sourceAddress=c.r[3],stateAddress=c.r[4];
    if(sp<0x80000040u || sp>=0x90000000u || !inArenaN(sp-64u,64u))return false;
    u8* const M = memBase();
    u8* const frame=arenaPtrM(M, sp-64u);
    const u8* header=fastRankReadM(M, sourceAddress,12);
    if(!header || nativeOverlap(frame,64,header,12))return false;
    const u32 flags=header[0];
    if(flags&2){
        u8* output=fastRankWriteM(M, stateAddress,4);const u32 value=ld32be(header+4);
        if(!output || !std::isfinite(bflt(value)) || nativeOverlap(output,4,header,12) || nativeOverlap(output,4,frame,64))return false;
        st32be(output,value);return true;
    }
    if(!std::isfinite(c.f[1]))return false;
    u8* state=fastRankRwM(M, stateAddress,16);
    if(!state || nativeOverlap(state,16,frame,64) || nativeOverlap(state,16,header,12))return false;
    const bool floatTime=(flags&9)!=0,fullCoefficients=(flags&8)!=0,storedC=(flags&4)!=0;
    const u32 stride=2*((fullCoefficients?8u:storedC?5u:4u)+(floatTime?2u:1u));
    const u32 first=sourceAddress+12,end=ld32be(state+8),initialCursor=ld32be(state+4);
    if(first<sourceAddress || end<=first || (end-first)%stride || (end-first)/stride>4096 ||
       initialCursor<first || initialCursor>=end || (initialCursor-first)%stride)return false;
    const u32 bytes=end-first+stride;const u8* records=fastRankReadM(M, first,bytes);
    if(!records || nativeOverlap(records,bytes,state,16) || nativeOverlap(records,bytes,frame,64))return false;
    double xScale=1,yScale=1,factor=s2d(ld32be(header+4));
    if(!floatTime || !fullCoefficients){
        const u8* constants=arenaPtrM(M, 0x80096a20u);
        if(nativeOverlap(constants,24,state,16) || nativeOverlap(constants,24,frame,64))return false;
        if((!floatTime || !fullCoefficients) && (ld32be(constants+8)!=0x43300000u || ld32be(constants+12)!=0x80000000u))return false;
        if(!floatTime && (ld32be(constants+16)!=0x43300000u || ld32be(constants+20)!=0))return false;
        xScale=s2d(ld32be(constants));yScale=s2d(ld32be(constants+4));
        if((!floatTime && !std::isfinite(xScale)) || (!fullCoefficients && (!std::isfinite(yScale)||!std::isfinite(factor))))return false;
    }
    auto half=[](const u8* p){return u32(p[0])*256+p[1];};
    auto timeAt=[&](u32 cursor){const u8* p=records+(cursor-first);return floatTime?bflt(ld32be(p)):float(double(half(p))*xScale);};
    const float firstTime=floatTime?bflt(ld32be(records)):float(double(s16(half(records)))*xScale);
    const float lastTime=bflt(ld32be(header+8)),previousTime=bflt(ld32be(state+12));
    if(!std::isfinite(firstTime)||!std::isfinite(lastTime)||!std::isfinite(previousTime))return false;
    double time=c.f[1];if(time<firstTime)time=firstTime;else if(time>lastTime)time=lastTime;
    u32 cursor=initialCursor;const bool update=time!=previousTime;unsigned visited=0;
    if(time<previousTime){
        for(;;){
            const float at=timeAt(cursor);if(!std::isfinite(at))return false;if(!(time<at))break;
            if((g_irqPending && !g_oracleIo) || ++visited>4096 || cursor<first+stride)return false;cursor-=stride;
        }
    }else if(time>previousTime){
        while(cursor<end-stride){
            const float at=timeAt(cursor+stride);if(!std::isfinite(at))return false;if(!(time>=at))break;
            if((g_irqPending && !g_oracleIo) || ++visited>4096)return false;cursor+=stride;
        }
    }
    const float currentTime=timeAt(cursor),nextTime=timeAt(cursor+stride);
    if(!std::isfinite(currentTime)||!std::isfinite(nextTime))return false;
    const float interval=float(double(nextTime)-double(currentTime)),elapsed=float(time-double(currentTime));
    if(!std::isfinite(interval)||!std::isfinite(elapsed))return false;
    const u8* coefficients=records+(cursor-first)+(floatTime?4:2);
    double a,b,linear,constant;
    if(fullCoefficients){
        a=s2d(ld32be(coefficients));b=s2d(ld32be(coefficients+4));linear=s2d(ld32be(coefficients+8));constant=s2d(ld32be(coefficients+12));
    }else{
        a=s2d(ld32be(coefficients+2)&0xffffff00u);b=s2d(ld32be(coefficients+5)&0xffffff00u);
        constant=rsingle(double(s16(half(coefficients)))*yScale);constant=rsingle(constant*factor);
        if(storedC){linear=rsingle(double(s16(half(coefficients+8)))*yScale);linear=rsingle(linear*factor);}
        else{
            if(interval==0)return false;
            double adjustment=rsingle(double(interval)*a);adjustment=rsingle(b+adjustment);adjustment=rsingle(double(interval)*adjustment);
            linear=rsingle(double(s16(half(coefficients+stride)))*yScale);linear=rsingle(factor*linear);
            linear=rsingle(linear-constant);linear=rsingle(linear/double(interval));linear=rsingle(linear-adjustment);
        }
    }
    if(!std::isfinite(a)||!std::isfinite(b)||!std::isfinite(linear)||!std::isfinite(constant))return false;
    double result=rsingle(double(elapsed)*a);result=rsingle(b+result);result=rsingle(double(elapsed)*result);result=rsingle(linear+result);result=rsingle(double(elapsed)*result);result=rsingle(constant+result);
    if(!std::isfinite(result) || (g_irqPending && !g_oracleIo))return false;
    // RL-NX: The state is disjoint from all inputs and no guard remains.
    if(update){st32be(state+12,d2s(time));st32be(state+4,cursor);}
    st32be(state,d2s(result));c.f[1]=c.ps1[1]=linear;c.f[2]=c.ps1[2]=constant;
    return true;
}

// RL-NX: Stage 59 oriented segment/box interval clipping. Read-only preflight
// permits the original loop to handle any IRQ before native output is committed.
bool orientedSegmentBox(Ctx& c) {
    if(g_trace || RT_WATCHING() || (g_irqPending && !g_oracleIo) || c.gqr[0] || !std::isfinite(c.f[1]))return false;
    const u32 sp=c.r[1];if(sp<0x80000048u || sp>=0x90000000u)return false;
    u8* frame=nativeSpan(sp-72,72,true);u8* output=nativeSpan(c.r[8],64,true);
    std::array<const u8*,5> input={nativeSpan(c.r[3],12,false),nativeSpan(c.r[4],12,false),nativeSpan(c.r[5],36,false),nativeSpan(c.r[6],12,false),nativeSpan(c.r[7],12,false)};
    const u8* constants=nativeSpan(0x80098fe4,12,false);
    if(!frame || !output || !constants || nativeOverlap(frame,72,output,64) || nativeOverlap(constants,12,frame,72) || nativeOverlap(constants,12,output,64))return false;
    for(unsigned i=0;i<input.size();++i){const u32 n=i==2?36:12;if(!input[i] || nativeOverlap(input[i],n,frame,72) || nativeOverlap(input[i],n,output,64))return false;}
    std::array<float,3> start,velocity,delta,movement,extent;std::array<std::array<float,3>,3> basis;
    const float scale=bflt(d2s(c.f[1]));if(!std::isfinite(scale))return false;
    for(unsigned i=0;i<3;++i){
        start[i]=bflt(ld32be(input[0]+4*i));velocity[i]=bflt(ld32be(input[1]+4*i));
        const float center=bflt(ld32be(input[3]+4*i));extent[i]=bflt(ld32be(input[4]+4*i));
        delta[i]=float(double(start[i])-double(center));movement[i]=float(double(velocity[i])*double(scale));
        if(!std::isfinite(start[i])||!std::isfinite(velocity[i])||!std::isfinite(center)||!std::isfinite(extent[i])||!std::isfinite(delta[i])||!std::isfinite(movement[i]))return false;
        for(unsigned j=0;j<3;++j){basis[i][j]=bflt(ld32be(input[2]+12*i+4*j));if(!std::isfinite(basis[i][j]))return false;}
    }
    double near=s2d(ld32be(constants)),far=s2d(ld32be(constants+8));
    if(!std::isfinite(near)||!std::isfinite(far))return false;
    const double parallel=near;int face=0;bool hit=true;double f2=0,p2=0;
    auto dot=[&](const auto& axis,const auto& vector){
        const double x=rsingle(double(axis[0])*double(vector[0])),y=rsingle(double(axis[1])*double(vector[1]));
        p2=axis[2];f2=fma_(double(axis[2]),double(vector[2]),x);return rsingle(f2+y);
    };
    for(unsigned i=0;i<3;++i){
        const double position=dot(basis[i],delta),direction=dot(basis[i],movement),limit=extent[i];
        if(!std::isfinite(position)||!std::isfinite(direction)||!std::isfinite(f2))return false;
        if(parallel==direction)hit=position<=limit && position>=-limit;
        else{
            double fraction=rsingle(rsingle(limit-position)/direction);
            if(!std::isfinite(fraction))return false;
            if(direction<parallel){
                if(fraction>far)hit=false;
                else{
                    if(fraction>near){near=fraction;face=int(i)+1;}
                    fraction=rsingle(rsingle(-limit-position)/direction);
                    if(!std::isfinite(fraction))return false;
                    if(fraction<near)hit=false;else if(fraction<far)far=fraction;
                }
            }else{
                if(fraction<near)hit=false;
                else{
                    if(fraction<far)far=fraction;
                    fraction=rsingle(rsingle(-limit-position)/direction);
                    if(!std::isfinite(fraction))return false;
                    if(fraction>far)hit=false;else if(fraction>near){near=fraction;face=-int(i)-1;}
                }
            }
        }
        if(!hit)break;
        if(i<2 && (g_irqPending && !g_oracleIo))return false;
    }
    if((g_irqPending && !g_oracleIo))return false;
    double f1=delta[2],p1=f1;std::array<double,3> point{},normal{};
    if(hit){
        for(unsigned i=0;i<3;++i){point[i]=rsingle(fma_(double(movement[i]),near,double(start[i])));if(!std::isfinite(point[i]))return false;}
        f2=p2=point[2];
        if(!face){for(unsigned i=0;i<3;++i)normal[i]=-double(velocity[i]);f1=-double(velocity[2]);p1=velocity[2];}
        else{const unsigned axis=unsigned(face>0?face-1:-face-1);for(unsigned i=0;i<3;++i)normal[i]=(face>0?1.0:-1.0)*double(basis[axis][i]);}
    }
    // RL-NX: All guards complete. The private frame is dead at this leaf return.
    if(hit){
        st32be(output+60,d2s(near));for(unsigned i=0;i<3;++i){st32be(output+4*i,d2s(point[i]));st32be(output+36+4*i,d2s(normal[i]));}
        if(face>0)c.r[4]=c.r[5]+12*u32(face-1);else if(face<0)c.ca=1;
    }
    c.r[3]=hit;c.f[1]=f1;c.ps1[1]=p1;c.f[2]=f2;c.ps1[2]=p2;
    return true;
}

struct Entry {
    u32 address;bool (*native)(Ctx&);void (*translated)(Ctx&);
    bool disabled=false;u64 calls=0,fallbacks=0;
};
Entry entries[]={
{0x7fc0a8b4u,scaledObjectMatrix,f_7FC0A8B4_orig},
{0x7fd43364u,moveListNodeToHead,f_7FD43364_orig},
{0x800344acu,setAmbientColor,f_800344AC_orig},
{0x7fc0d820u,objectTagMatch,f_7FC0D820_orig},
{0x800366ecu,setTevColor,f_800366EC_orig},
{0x80033130u,beginPrimitiveClean,f_80033130_orig},
{0x7fc12848u,handleCachedPosition,f_7FC12848_orig},
{0x80035974u,textureCoordinateScale,f_80035974_orig},
{0x7fc0e1e0u,objectPositionAccessor,f_7FC0E1E0_orig},
{0x80031e54u,vertexDescriptor,f_80031E54_orig},
{0x80032340u,vertexAttributeFormat,f_80032340_orig},
{0x80036aecu,tevOrder,f_80036AEC_orig},
{0x800327d4u,textureCoordinateGenerator,f_800327D4_orig},
{0x80009ff8u,animationCurve,f_80009FF8_orig},
};
inline bool enabled(const Entry& entry){return g_hotMaster.load(std::memory_order_relaxed) && groupOn.load(std::memory_order_relaxed) && !entry.disabled;}
void note(const char* phase,const Entry& entry){
    logf("hot-native","%s %08X enabled=%d calls=%llu fallback=%llu",phase,entry.address,enabled(entry),
         (unsigned long long)entry.calls,(unsigned long long)entry.fallbacks);
}
// RL-NX (Stage131/164): Direct template dispatch without cross-TU hotMasterOn() or atomic RMW per call.
template<bool (*Native)(Ctx&), void (*Orig)(Ctx&)>
__attribute__((always_inline)) inline void runDirect(Entry& entry, Ctx& c){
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
    if(g_oracleIo && (entry.address==0x7fc0a8b4u || entry.address==0x7fc12848u) && c.gqr[0])
        logf("hot-oracle","%08X translated GQR fallback",entry.address); // RL-NX: Stage 51 proof of the guarded path.
    if(!g_oracleIo)
#endif
        ++entry.fallbacks;
    Orig(c);
}
} // namespace
void hotRanksTotals(const char* phase){for(const auto& entry:entries)note(phase,entry);}
// RL-NX (Stage150): GXBegin decline reasons for perfmon_switch.cpp [pm-150] (6 values, s_beginWhy order).
extern "C" void rlnxBeginCleanWhy(uint64_t* out){for(unsigned i=0;i<6;++i)out[i]=s_beginWhy[i].load(std::memory_order_relaxed);}
void hotRanksBoot(bool on){for(auto& entry:entries)entry.disabled=hotFunctionDisabled(entry.address);groupOn.store(on);}
void setHotRanks(bool on){groupOn.store(on);hotRanksTotals("ranks");}
bool hotRanksOn(){return groupOn.load();}
void hle_ScaledMatrixHot(Ctx& c){runDirect<scaledObjectMatrix,f_7FC0A8B4_orig>(entries[0],c);}
void hle_MoveNodeFrontHot(Ctx& c){runDirect<moveListNodeToHead,f_7FD43364_orig>(entries[1],c);}
void hle_AmbientColorHot(Ctx& c){runDirect<setAmbientColor,f_800344AC_orig>(entries[2],c);}
void hle_ObjectTagMatchHot(Ctx& c){runDirect<objectTagMatch,f_7FC0D820_orig>(entries[3],c);}
void hle_TevColorHot(Ctx& c){runDirect<setTevColor,f_800366EC_orig>(entries[4],c);}
void hle_BeginCleanHot(Ctx& c){runDirect<beginPrimitiveClean,f_80033130_orig>(entries[5],c);}
void hle_HandlePositionHot(Ctx& c){runDirect<handleCachedPosition,f_7FC12848_orig>(entries[6],c);}
void hle_TextureCoordScaleHot(Ctx& c){runDirect<textureCoordinateScale,f_80035974_orig>(entries[7],c);}
void hle_ObjectPositionAccessorHot(Ctx& c){runDirect<objectPositionAccessor,f_7FC0E1E0_orig>(entries[8],c);}
void hle_VertexDescriptorHot(Ctx& c){runDirect<vertexDescriptor,f_80031E54_orig>(entries[9],c);}
void hle_VertexAttributeFormatHot(Ctx& c){runDirect<vertexAttributeFormat,f_80032340_orig>(entries[10],c);}
void hle_TevOrderHot(Ctx& c){runDirect<tevOrder,f_80036AEC_orig>(entries[11],c);}
void hle_TextureCoordGeneratorHot(Ctx& c){runDirect<textureCoordinateGenerator,f_800327D4_orig>(entries[12],c);}
void hle_AnimationCurveHot(Ctx& c){runDirect<animationCurve,f_80009FF8_orig>(entries[13],c);}



#if defined(RL_NX_ORACLE)
bool hotRanksFixtureActive=false;
void hotRanksOracleFrame(const Ctx& saved){
    if(!hotMasterOn() || !groupOn.load())return;
    constexpr u32 base=0x8f070000,root=0x80095b60;
    static std::array<u8,0xc000> prior;const u32 priorRoot=rd32(root);
    memcpy(prior.data(),arenaPtr(base),prior.size());memset(arenaPtr(base),0,prior.size());wr32(root,base+0x4000);
    for(unsigned i=0;i<12;++i)wr32(base+0x1000+4*i,fbits(float(i)+.25f));wr32(base+0x1040,fbits(1.25f));
    wr32(base+0x3000,0x12345678);
    const u32 list=base+0x6000,nodes=base+0x7000;
    wr32(list,3);wr32(list+12,nodes);wr32(list+16,nodes+32);wr32(list+20,nodes);
    for(unsigned i=0;i<3;++i){wr32(nodes+16*i,i?nodes+16*(i-1):0);wr32(nodes+16*i+4,i<2?nodes+16*(i+1):0);}
    const u32 object=base+0x8000,tags=base+0x9000;
    for(unsigned i=0;i<8;++i)wr32(object+72+4*i,10+i);wr8(object+121,8);
    wr32(tags,99);wr32(tags+4,15);wr32(tags+8,99);
    // RL-NX: Stage 48 generation-handle fixture temporarily lends a resident VM page.
    constexpr u32 handlePage=(0x7fdec000u-kVmStart)>>12;
    u8* priorRead=g_vmRead[handlePage];u8* priorWrite=g_vmWrite[handlePage];
    g_vmRead[handlePage]=g_vmWrite[handlePage]=arenaPtr(base+0xa000);
    wr32(0x7fdecef4,base+0x600);wr32(0x7fdecef8,base+0x800);
    wr32(base+0x604,object);wr32(base+0x804,1);wr8(object+529,1);
    // RL-NX: Stage 50 accessor uses the same cached generation handle.
    for(unsigned i=0;i<17;++i)wr32(base+0x5084+4*i,fbits(float(i)+.5f));
    wr32(base+0x50c8,0x1001);wr32(base+0x4460,0x00123456);wr32(base+0x4480,5);
    hotRanksFixtureActive=true;
    for(auto& entry:entries){
        Ctx c=saved;c.r[1]=base+0xb000;c.r[2]=0x8009ea20;c.r[13]=0x8009ada0;c.gqr[0]=0;c.lr=0x7fc12340;
        c.r[3]=base+0x1000;c.r[4]=base+0x2000;
        if(entry.address==0x7fd43364){c.r[3]=list;c.r[4]=2;}
        if(entry.address==0x800344ac){c.r[3]=4;c.r[4]=base+0x3000;}
        if(entry.address==0x800366ec){c.r[3]=2;c.r[4]=base+0x3000;}
        if(entry.address==0x80033130){c.r[3]=0x90;c.r[4]=0;c.r[5]=3;wr32(base+0x4000,0);wr32(base+0x44f0,0);}
        if(entry.address==0x7fc0d820){c.r[3]=object;c.r[4]=tags;c.r[5]=3;}
        if(entry.address==0x7fc12848){c.r[4]=0x1001;c.r[5]=base+0x2000;}
        if(entry.address==0x80035974){c.r[3]=1;c.r[4]=2;}
        if(entry.address==0x7fc0e1e0){c.r[3]=base+0x5000;}
        if(entry.address==0x80031e54){c.r[3]=9;c.r[4]=3;}
        if(entry.address==0x80032340){c.r[3]=2;c.r[4]=9;c.r[5]=1;c.r[6]=4;c.r[7]=0;}
        if(entry.address==0x80036aec){c.r[3]=3;c.r[4]=2;c.r[5]=1;c.r[6]=4;}
        if(entry.address==0x800327d4){c.r[3]=2;c.r[4]=0;c.r[5]=0;c.r[6]=30;c.r[7]=1;c.r[8]=64;}

        // RL-NX: Stage 57. A separate process selects each encoding so the
        // oracle's once-per-address rule proves all six native branches.
        if(entry.address==0x80009ff8){
            unsigned variant=0;if(const char* v=getenv("R2_HOT_CURVE_VARIANT"))variant=unsigned(strtoul(v,nullptr,10));
            constexpr u8 kinds[]={2,8,5,4,1,0};variant%=6;const u8 flags=kinds[variant];
            const bool floatTime=(flags&9)!=0,full=(flags&8)!=0,storedC=(flags&4)!=0;
            const u32 source=base+0xc00,state=base+0xd00,stride=2*((full?8u:storedC?5u:4u)+(floatTime?2u:1u));
            wr8(source,flags);wr32(source+4,fbits(.5f));wr32(source+8,fbits(2.0f));
            for(unsigned j=0;j<3;++j){
                const u32 key=source+12+j*stride,coeff=key+(floatTime?4u:2u);
                if(floatTime)wr32(key,fbits(float(j)));else wr16(key,u16(128*j));
                if(full){for(unsigned k=0;k<4;++k)wr32(coeff+4*k,fbits(float(k+1)*.125f));}
                else{
                    wr16(coeff,u16(1024+256*j));
                    for(unsigned offset:{2u,5u}){const u32 bits=fbits(offset==2?.125f:-.25f);for(unsigned k=0;k<3;++k)wr8(coeff+offset+k,u8(bits>>(24-8*k)));}
                    if(storedC)wr16(coeff+8,u16(512));
                }
            }
            wr32(state,fbits(-1.0f));wr32(state+4,source+12);wr32(state+8,source+12+2*stride);wr32(state+12,0);
            c.r[3]=source;c.r[4]=state;c.f[1]=.5;
            logf("hot-oracle","80009FF8 fixture variant=%u flags=%u",variant,unsigned(flags));
        }

        // RL-NX: Stage 59 fixture is prepared for a later, explicitly resumed test session.
        if(entry.address==0x7fca8eac){
            for(unsigned i=0;i<6;++i)c.r[3+i]=base+0x1200+0x100*i;
            for(unsigned i=0;i<3;++i){
                wr32(c.r[3]+4*i,fbits(i?0.0f:-2.0f));wr32(c.r[4]+4*i,fbits(i?0.0f:4.0f));
                wr32(c.r[6]+4*i,0);wr32(c.r[7]+4*i,fbits(1.0f));
                for(unsigned j=0;j<3;++j)wr32(c.r[5]+12*i+4*j,fbits(float(i==j)));
            }
            c.f[1]=1.0;
        }
        if(const char* q=getenv("R2_HOT_GQR_FIXTURE")) // RL-NX: Stage 51 quantized fallback fixture.
            if(entry.address==0x7fc0a8b4u || entry.address==0x7fc12848u)c.gqr[0]=u32(strtoul(q,nullptr,16));
        oracleProbe(entry.address,c);
    }
    hotRanksFixtureActive=false;g_vmRead[handlePage]=priorRead;g_vmWrite[handlePage]=priorWrite;
    memcpy(arenaPtr(base),prior.data(),prior.size());wr32(root,priorRoot);
}
#endif
} // namespace rt
