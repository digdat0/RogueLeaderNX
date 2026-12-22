// RL-NX: Stage 23. Native array preparation and ordered bulk submission for hot GX routines.
#include "funcs.h"
#include "runtime.h"
#include "native_span.h"
#include "native_fifo.h"
#include "hw/gx_fifo.h"
#include <atomic>

namespace rt {
namespace {
namespace nf=native_fifo;
std::atomic<bool> s_nativeFifo{false};
bool ready(){return !RT_WATCHING()&&s_nativeFifo.load(std::memory_order_relaxed)&&gxNativeFifoReady();} // RL-NX: retain watched guest stores.
u8* context(){return nativeSpan(rd32(0x80095b60u),0x4f4,true);}
void half(u8* p,u32 value){p[0]=u8(value>>8);p[1]=u8(value);}
void word(u8* p,u32 value){st32be(p,value);}
void note(unsigned bytes) {
    if(g_oracleIo)return;
    static u64 calls=0,total=0;total+=bytes;++calls;
    if(calls<=2||!(calls&(calls-1)))logf("native-fifo","calls=%llu bytes=%llu",
        (unsigned long long)calls,(unsigned long long)total);
}
template<unsigned N> void submit(const nf::Packet<N>& packet){gxNativeFifoAppend(packet.bytes.data(),packet.length);note(packet.length);}
// RL-NX: These helper routines load all their source values before their first FIFO store.
bool matrix(Ctx& c,unsigned words,u32 address,bool header,bool normal,bool parent) {
    if(!ready()||c.gqr[0])return false;
    u8* p=nativeSpan(c.r[3],words*4,false);if(!p)return false;
    nf::Packet<53> packet;
    if(header)packet.xf(normal?9:words,address);
    if(normal){for(unsigned row=0;row<3;++row)packet.raw(p+row*16,12);}
    else packet.raw(p,words*4);
    // RL-NX: Scalar lfs copies into both halves; paired loads retain the two source words.
    const float f1=nf::real(nf::load(p+8)),ps1=normal?f1:nf::real(nf::load(p+12));
    const float f2=nf::real(nf::load(p+16)),ps2=nf::real(nf::load(p+20));
    if(parent)wr32(c.r[1]+4,c.lr);
    submit(packet);c.f[1]=double(f1);c.ps1[1]=double(ps1);c.f[2]=double(f2);c.ps1[2]=double(ps2);
    if(parent)c.r[4]=0xcc008000u;
    return true;
}
} // namespace
void setNativeFifo(bool on){s_nativeFifo.store(on,std::memory_order_relaxed);logf("native-fifo","NATIVE FIFO %s (R2_NATIVE_FIFO / - menu NATIVE FIFO)",on?"on":"off");}
bool nativeFifoOn(){return s_nativeFifo.load(std::memory_order_relaxed);}
#if defined(RL_NX_ORACLE)
#define RL_FIFO_PROBE(pc) oracleProbe(pc,c) // RL-NX: HLE wrappers need explicit native entry probes.
#else
#define RL_FIFO_PROBE(pc) ((void)0)
#endif

void hle_GxObjectMatrix(Ctx& c) {
    RL_FIFO_PROBE(0x7fd27418u);
    if(ready()&&!c.gqr[0])if(u8* p=nativeSpan(c.r[3],48,false)) {
        const auto result=nf::objectMatrix(p,c.f[1]);submit(result.packet);
        c.f[2]=double(result.f2);c.ps1[2]=double(result.ps2);return;
    }
    f_7FD27418_orig(c);
}
void hle_GxArrayNative(Ctx& c) {
    RL_FIFO_PROBE(0x80032738u);
    if(ready()&&c.r[3]>=9&&c.r[3]<=25) {
        const u32 attr=c.r[3]==25?10:c.r[3],index=attr-9,slot=index-12;
        u8* state=slot<4?context():nullptr;
        if(slot>=4||state) {
            const u32 base=c.r[4]&0x3fffffffu,stride=c.r[5]&255;
            // RL-NX (Stage167): base and stride leave as one 12-byte append: the same bytes in the same order, half the
            // gather-pipe calls (five arrays per submesh made this the largest gxNativeFifoAppend caller).
            nf::Packet<12> packet;packet.cp(index|0xa0,base);packet.cp(index|0xb0,stride);submit(packet);
            if(slot<4){word(state+slot*4+0x88,base);word(state+slot*4+0x98,stride);}
            c.ca=index>=12;c.r[3]=slot<4?rd32(0x80095b60u)+slot*4:0xcc010000u;c.r[4]=stride;return;
        }
    }
    f_80032738_orig(c);
}
void hle_GxVatNative(Ctx& c) {
    RL_FIFO_PROBE(0x8003269cu);
    if(ready())if(u8* state=context()) {
        const u8 dirty=state[0x4ee];nf::Packet<144> packet;
        for(unsigned i=0;i<8;++i)if(dirty&(1u<<i)) {
            const u32 a=ld32be(state+0x1c+i*4),b=ld32be(state+0x3c+i*4),d=ld32be(state+0x5c+i*4);
            packet.cp(i|0x70,a);packet.cp(i|0x80,b);packet.cp(i|0x90,d);c.r[4]=b;
        }
        submit(packet);state[0x4ee]=0;c.r[3]=rd32(0x80095b60u);return;
    }
    f_8003269C_orig(c);
}
void hle_GxCurrentMatrix(Ctx& c) {
    RL_FIFO_PROBE(0x80037bb4u);
    if(ready())if(u8* state=context()) {
        nf::Packet<9> packet;packet.xf(1,0x1005);packet.word(c.r[3]);submit(packet);
        half(state+2,0);c.r[4]=rd32(0x80095b60u);return;
    }
    f_80037BB4_orig(c);
}
void hle_GxMatrixIndexSync(Ctx& c) {
    RL_FIFO_PROBE(0x80037bdcu);
    if(ready())if(u8* state=context()) {
        const bool first=s32(c.r[3])<5;const u32 value=ld32be(state+(first?0x80:0x84));
        nf::Packet<15> packet;packet.cp(first?0x30:0x40,value);packet.xf(1,first?0x1018:0x1019);packet.word(value);submit(packet);
        half(state+2,0);c.r[3]=rd32(0x80095b60u);c.r[4]=value;return;
    }
    f_80037BDC_orig(c);
}
void hle_GxDisplayListNative(Ctx& c) {
    RL_FIFO_PROBE(0x800375acu);
    if(ready())if(u8* state=context())if(!ld32be(state+0x4f0)&&!ld32be(state)) {
        nf::Packet<9> packet;packet.byte(0x40);packet.word(c.r[3]);packet.word(c.r[4]);
        wr32(c.r[1]+4,c.lr);submit(packet);c.r[3]=0xcc010000u;return;
    }
    f_800375AC_orig(c);
}
void hle_GxPositionStream(Ctx& c){RL_FIFO_PROBE(0x800376f0u);if(c.r[4]==0xcc008000u&&matrix(c,12,0,false,false,false))return;f_800376F0_orig(c);}
void hle_GxNormalStream(Ctx& c){RL_FIFO_PROBE(0x80037724u);if(c.r[4]==0xcc008000u&&matrix(c,12,0,false,true,false))return;f_80037724_orig(c);}
void hle_GxTextureStream(Ctx& c){RL_FIFO_PROBE(0x80037758u);if(c.r[4]==0xcc008000u&&matrix(c,8,0,false,false,false))return;f_80037758_orig(c);}
void hle_GxPositionMatrix(Ctx& c){RL_FIFO_PROBE(0x8003777cu);if(c.r[4]<64&&matrix(c,12,c.r[4]*4,true,false,true))return;f_8003777C_orig(c);}
void hle_GxNormalMatrix(Ctx& c){RL_FIFO_PROBE(0x800377e8u);if(c.r[4]<64&&matrix(c,12,c.r[4]*3+0x400,true,true,true))return;f_800377E8_orig(c);}
void hle_GxTextureMatrix(Ctx& c){
    RL_FIFO_PROBE(0x80037898u);
    // RL-NX: Other enum values have inconsistent count/payload lengths in the original; leave them intact.
    if(c.r[5]<=1 && c.r[4]<256) {
        const u32 address=c.r[4]>=64?(c.r[4]-64)*4+0x500:c.r[4]*4;
        if(matrix(c,c.r[5]?8:12,address,true,false,true))return;
    }
    f_80037898_orig(c);
}
void hle_GxPositionIndexed(Ctx& c){
    RL_FIFO_PROBE(0x800377b8u);
    if(ready()){nf::Packet<5> p;p.byte(0x20);p.word((c.r[3]<<16)|((c.r[4]*4&0xfff)|0xb000));submit(p);c.r[4]=c.r[3]&65535;c.r[3]=0xcc010000u;return;}f_800377B8_orig(c);
}
void hle_GxNormalIndexed(Ctx& c){
    RL_FIFO_PROBE(0x80037828u);
    if(ready()){nf::Packet<5> p;p.byte(0x28);p.word((c.r[3]<<16)|((c.r[4]*3+0x400)&0xfff)|0x8000);submit(p);c.r[4]=c.r[3]&65535;c.r[3]=0xcc010000u;return;}f_80037828_orig(c);
}
void hle_GxTextureIndexed(Ctx& c){
    RL_FIFO_PROBE(0x8003791cu);
    if(ready()){const u32 address=c.r[4]>=64?(c.r[4]-64)*4+0x500:c.r[4]*4;nf::Packet<5> p;p.byte(0x30);p.word((c.r[3]<<16)|((address&0xfff)|((c.r[5]==1?7:11)<<12)));submit(p);c.r[4]=c.r[3]&65535;c.r[3]=0xcc010000u;return;}f_8003791C_orig(c);
}
#undef RL_FIFO_PROBE
} // namespace rt
