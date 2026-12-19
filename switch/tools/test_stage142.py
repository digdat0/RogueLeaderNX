"""Compare production Stage 142 terrain kernels with scalar results and check FIFO boundaries."""
from pathlib import Path
import subprocess
import tempfile
import sys

def part(path, start, end):
    s = Path(path).read_text(encoding="utf8")
    i = s.index(start)
    return s[i:s.index(end,i)]

hot = 'src/runtime/hle_hot_culling.cpp'
fifo = 'src/runtime/hw/gx_fifo.cpp'
code = r"""
#include <algorithm>
#include <cassert>
#include <bit>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <cstdint>
#include <random>
using u8=uint8_t; using u16=uint16_t; using u32=uint32_t;
using s8=int8_t; using s16=int16_t; using s32=int32_t;
#define __SWITCH__ 1
#define RT_WATCHING() false
bool enabled=true;
namespace s136 {
enum {Stage138,Pack,StripX,StripZ,Blended,ShadowFast,ShadowScalar,Packet,FifoBytes,DirectBytes,BpSpace,Halted,Unlinked};
unsigned long long totals[16];
bool on(int){return enabled;}
void note138(int k,u32 n=1){totals[k]+=n;}
void add(int,u32){}
}
struct Ctx {u32 r[32],gqr[8];};
u8 ram[65536],globals[1024],packet[3000];
bool g_trace=false,spans=true;
bool inArenaN(u32 a,u32 n){return a<=sizeof(ram)-n;}
u8* memBase(){return ram;}
u8* arenaPtrM(u8*,u32 a){assert(a<65536);return ram+a;}
u8* arenaPtr(u32 a){return a==0x80099234u ? globals : arenaPtrM(ram,a);}
u8* fastReadSpanLeaf(u32 a,u32 n){
 if (a>=0x7FDF5E60 && a<0x7FDF6260) return globals+(a-0x7FDF5E60);
 if (!spans && n>16) return nullptr;
 assert(inArenaN(a,n));return ram+a;
}
u8* fastWriteSpanLeaf(u32 a,u32 n){return fastReadSpanLeaf(a,n);}
u32 ld32be(const u8* p){u32 v;memcpy(&v,p,4);return __builtin_bswap32(v);}
void st32be(u8* p,u32 v){v=__builtin_bswap32(v);memcpy(p,&v,4);}
void st16beLeaf(u8* p,u16 v){v=__builtin_bswap16(v);memcpy(p,&v,2);}
float bflt(u32 v){return std::bit_cast<float>(v);}
float fmaF(float a,float b,float c){return std::fma(a,b,c);}
u32 rd8(u8*,u32){abort();} u32 rd16(u8*,u32){abort();} u32 rd32(u8*,u32){abort();}
void wr8(u8*,u32,u32){abort();}
void f_7FCBED90_orig(Ctx&){abort();}
void f_7FCC3494_orig(Ctx&){abort();}
void f_7FCC37DC_orig(Ctx&){abort();}
bool gxNativeFifoReady(){return true;}
namespace terrain {
u8* gxPacketSpace(u8* p,u32){return p;}
void gxPacketFinish(u8* p,u8*,u32 n){assert(n<sizeof(packet));memcpy(packet,p,n);}
"""
def terrain(path):
    return (part(path,"static inline u16 qS16Leaf","// RL-NX (Stage115): 0x7FCC1B8C") +
            part(path,"void hle_TerrainShadowFilterHot(Ctx& c) {","\n#endif\n\n#if defined(RL_NX_ORACLE)"))

code += terrain(hot) + "\n}\n"
if len(sys.argv)>1:
    code += "namespace reference { using terrain::gxPacketSpace; using terrain::gxPacketFinish;\n"+terrain(sys.argv[1])+"\n}\n"
else:
    code += "namespace reference = terrain;\n"

code += r"""
std::mt19937 rng(142);
void compare(Ctx c,void(*old)(Ctx&),void(*now)(Ctx&)){
 static u8 init[65536],expected[65536],output[3000];
 memcpy(init,ram,sizeof ram);
 memset(packet,0xcd,sizeof packet);
 Ctx ref=c;
 enabled=false;old(ref);
 memcpy(expected,ram,sizeof ram);
 memcpy(output,packet,sizeof packet);
 memcpy(ram,init,sizeof ram);
 memset(packet,0xcd,sizeof packet);
 enabled=true;now(c);
 assert(!memcmp(&ref,&c,sizeof c));
 assert(!memcmp(ram,expected,sizeof ram));
 assert(!memcmp(output,packet,sizeof packet));
}
void strips(){
 st32be(globals,0x3f800000);
 for (int i=0;i<20000;i++){
    Ctx c={{},{0,0x08070804,0x07070807,0x01040104,0x01060106,0x00040004,0x10050707,0x00060006}};
    for(int k=3;k<=10;k++)c.r[k]=rng();
    c.r[5]=2+2*(rng()%128);
    c.r[7]=rng()%3-1;
    c.r[8]=i%5 ? rng()%0x8000000 : (i%2?0:0x8000000);
    if(i%3){c.r[9]=rng()%2048-1024;c.r[10]=rng()%128-64;}
    for(int k=0;k<4;k++){
        st32be(ram+8+k*4,64+k*16);
        st32be(ram+64+k*4,4096+k*4096);
        st32be(ram+80+k*4,32);
        st32be(ram+96+k*4,rng()%130);
        st32be(ram+112+k*4,20000+k*1024);
    }
    if(i%2)compare(c,reference::hle_TerrainStrip3494Hot,terrain::hle_TerrainStrip3494Hot);
    else compare(c,reference::hle_TerrainStrip37DCHot,terrain::hle_TerrainStrip37DCHot);
 }
}
void shadow(){
 st32be(globals+128,512);
 for(int k=0;k<120;k++)st32be(ram+512+k*4,30000);
 for(int k=0;k<300;k++)st16beLeaf(ram+30000+2*k,1000+k);
 for(int i=0;i<10000;i++){
    Ctx c={};
    spans=i%7;
    st32be(globals+0x368,rng()%256);st32be(globals+0x36c,rng()%256);
    c.r[3]=8192;c.r[4]=1+rng()%256;c.r[5]=20;
    c.r[6]=256;c.r[7]=40000;c.r[9]=4+rng()%4;c.r[8]=1u<<c.r[9];c.r[10]=256;
    c.r[16]=rng();c.r[20]=rng();
    st32be(ram+8,i%2?2:4);st32be(ram+12,512);st32be(ram+16,512+3*c.r[8]);
    st32be(ram+256,2);st32be(ram+260,3+rng()%18);
    st32be(ram+264,24);st32be(ram+268,25+rng()%6);
    for(int k=-256;k<1600;k++)ram[8192+7*k+5]=i%3==0 ? 0 : rng()%11 ? (rng()%4?0:255) : 1+rng()%7;
    compare(c,reference::hle_TerrainShadowFilterHot,terrain::hle_TerrainShadowFilterHot);
 }
 assert(s136::totals[s136::ShadowFast] && s136::totals[s136::ShadowScalar]);
}
constexpr u32 CR_LINK=1, CR_READ=2, CR_BP=4, CR_OVFINT=8, CR_UNFINT=16,kGuestRamSize=65536;
bool g_oracleIo=false,s_gpAsync=true,s_gpRaw=true,s_chunkSink=true,s_bpHit=false;
u32 s_cpCr=3,s_piEnd=65504,s_cpEnd=s_piEnd,s_cpBase=0,s_piBase=0,s_piWp,s_cpWp,s_cpRp,s_cpBp;
u8 g_ram[65536],s_gp[64],raw[65536],scratch[16384],expected[16416];
u32 pending;
u32 gpLen(){return pending;}
void gpSetLen(u32 n){pending=n;}
void copy32xN(u8* a,const u8* b,u32 n){assert(n && !(n%32));memcpy(a,b,n);}
bool fallback;
void gxNativeFifoAppend(const u8*,u32){fallback=true;}
struct {u8* cur; u8* limit; u32 len,wrLocal;} g_rlnxRawFast;
struct {u32 bytes;}s_stats;
""" + part(fifo,"__attribute__((always_inline)) static inline void copySmall32","__attribute__((always_inline)) inline void pushRawLocal32") + part(fifo,"u8* gxPacketSpace","void gxNativeFifoAppend(") + r"""
int main(){
 for(auto& v:ram)v=rng();
 strips();shadow();
 for(unsigned mode=0;mode<5;mode++)for(unsigned k=0;k<32;k++)for(unsigned n=32;n<=3584;n++){
    memset(g_ram,0xee,n+128);
    memcpy(expected,ram,n+k);memcpy(s_gp,ram,k);pending=k;
    s_cpWp=64;s_piWp=0x20000040;s_cpRp=mode<2?64:32;
    s_cpCr=mode==0?3:mode==1?7:mode==2?0:mode==3?1:7;
    s_cpBp=mode==1?8192:32;s_bpHit=mode==4;
    s_stats.bytes=0;g_rlnxRawFast={raw,raw+n+k,13,23};fallback=false;
    auto* p=gxPacketSpace(scratch,n);
    assert(p==(mode<2?raw+k:scratch));memcpy(p,expected+k,n);
    gxPacketFinish(p,scratch,n);
    u32 run=(n+k)&~31u;
    assert(!fallback && s_stats.bytes==run && pending==n+k-run);
    assert(!memcmp(g_ram+64,expected,run) && !memcmp(s_gp,expected+run,pending));
    assert(g_ram[63]==0xee && g_ram[64+run]==0xee && s_piWp==0x20000040+run);
    assert(s_cpWp==(mode==2?64:64+run) && s_cpRp==(mode<2?64+run:32));
    assert(g_rlnxRawFast.cur==raw+(mode<2?run:0));
    if(mode<2)assert(!memcmp(raw,expected,run));
 }
 s_cpWp=s_piWp=s_cpRp=64;s_cpBp=96;s_bpHit=false;pending=0;
 assert(gxPacketSpace(scratch,64)==scratch);
 s_cpBp=64;assert(gxPacketSpace(scratch,64)==scratch);
 s_cpBp=32;assert(gxPacketSpace(scratch,64)==raw);
 s_cpCr=1|CR_OVFINT;
 auto reject=[](){fallback=false;gxPacketFinish(scratch,scratch,64);assert(fallback);};
 reject();s_cpCr=1;enabled=false;reject();enabled=true;
 s_cpWp=s_piWp=65504;reject();
 puts("20000 strips, 10000 shadow cases and 568480 packet cases passed");
}
"""
with tempfile.TemporaryDirectory(dir='build-switch/tmp') as tmp:
    path=Path(tmp)/'terrain.cpp'
    path.write_text(code,encoding='utf8')
    exe=path.with_suffix('.exe')
    subprocess.run(['g++','-O2','-ffp-contract=off','-std=c++20',path,'-o',exe],check=True)
    subprocess.run([exe],check=True)
