"""Differential tile test. Requires the locally regenerated Stage 139 guest code."""
from pathlib import Path
import subprocess
import tempfile

def part(path, start, end):
    s = Path(path).read_text()
    i = s.index(start)
    return s[i:s.index(end, i)]

hot = 'src/runtime/hle_hot_culling.cpp'
generated = part('build-switch/gen/code_037.cpp', 'void f_7FCC068C_orig(', 'void f_7FCC0A00(')
# Continuation returns the last completed node in r18. Regeneration must
# preserve the generated caller's spill/reload before following that link.
caller = part('build-switch/gen/code_037.cpp', 'L_7FCC0EBC:', 'L_7FCC0EFC:')
before, after = caller.split('f_7FCC068C(c);')
for field in ('c.lr = 0x7FCC0ED4u;', 'c.r[18] = r18;', 'c.r[27] = r27;',
              'c.r[28] = r28;', 'c.r[30] = r30;', 'c.f[31] = s2d(fbits(f31))'):
    assert field in before, field
assert after.index('r18 = c.r[18];') < after.index('rd16V(M, (r18 + 0x00000002u))')
assert 'safepoint(c, 0x7FCC0EBCu)' in after
code = r'''
#include <algorithm>
#include <cassert>
#include <bit>
#include <cstdio>
#include <cstring>
#include <cstdint>
#include <random>
#include <vector>
using u8=uint8_t;using u16=uint16_t;using u32=uint32_t;using u64=uint64_t;
using s32=int32_t;using s16=int16_t;using s8=int8_t;
struct Ctx {u32 r[32],lr,ca; double f[32],ps1[32]; u8 cr[8];};
namespace s136 {enum{Grid,Emit4,Emit6,Emit10,Emit18,DirectGrid,Tile,ChainTiles};void note138(int){}}
int interruptAfter=-1;
bool g_irqPending=false,g_trace=false,g_oracleIo=false;
bool gxNativeFifoReady(){return true;}
#define RT_WATCHING() false
constexpr unsigned kGuestRamSize=1<<24;
u8 arena[kGuestRamSize];
u8* memBase(){return arena;}
u8* stackPtr(u8*,u32 a){return arena+(a&0xffffff);}
u8* nativeSpan(u32 a,u32,bool){return stackPtr(nullptr,a);}
bool nativeOverlap(const u8* p,unsigned n,const u8* q,unsigned m){return p<q+m&&q<p+n;}
void st32be(u8* p,u32 x){x=__builtin_bswap32(x);memcpy(p,&x,4);}
u32 ld32be(const u8* p){u32 x;memcpy(&x,p,4);return __builtin_bswap32(x);}
u32 fbits(float x){return std::bit_cast<u32>(x);}
float bflt(u32 x){return std::bit_cast<float>(x);}
u64 dbits(double x){return std::bit_cast<u64>(x);}
double bdbl(u64 x){return std::bit_cast<double>(x);}
double s2d(u32 x){return bflt(x);}
u32 d2s(double x){return fbits(float(x));}
double rsingle(double x){return float(x);}
u32 rotl(u32 x,unsigned n){return std::rotl(x,int(n));}
u32 slw(u32 x,unsigned n){return x<<n;}
u32 srawi(Ctx& c,u32 x,unsigned n){c.ca=0;return x>>n;}
u8 crU(u32 x,u32 y,u32){return x<y?8:x==y?2:4;}
u8 crS(s32 x,s32 y,u32){return x<y?8:x==y?2:4;}
void traceEnter(Ctx&,u32){abort();}
void f_7FC8E954_reg(Ctx&,double){abort();}
void f_7FC8F9F0(Ctx&){abort();}
void f_7FD2F26C(Ctx&){abort();}
void f_7FD2F168_reg(Ctx&){abort();}
void f_800330A4_reg(Ctx&){abort();}
u32 f_7FCC5820_reg(Ctx& c,u32 x){return c.r[3]=2*x+9;}
''' + part(hot,'static inline void st16beLeaf','// RL-NX (Stage139): fast') + r'''
void wr32S(u8* m,u32 a,u32 v){st32be(stackPtr(m,a),v);}
void wr64S(u8* m,u32 a,u64 v){wr32S(m,a,v>>32);wr32S(m,a+4,v);}
u32 rd32S(u8* m,u32 a){return ld32be(stackPtr(m,a));}
u64 rd64S(u8* m,u32 a){return (u64(rd32S(m,a))<<32)|rd32S(m,a+4);}
u32 rd32V(u8* m,u32 a){return rd32S(m,a);}
u32 rd16V(u8* m,u32 a){return rd32S(m,a)>>16;}
u32 rd8V(u8* m,u32 a){return *stackPtr(m,a);}
std::vector<u8> bytes;
void wr8PV(u8* m,u32 a,u32 v){if(a==0xcc008000) bytes.push_back(v); else *stackPtr(m,a)=v;}
void wr16PV(u8* m,u32 a,u32 v){st16beLeaf(stackPtr(m,a),v);}
void wr32PV(u8*,u32 a,u32 v){assert(a==0xcc008000);for(int i=24;i>=0;i-=8)bytes.push_back(v>>i);}
u8 ring[1219]; unsigned reserved=0; bool direct=false;
u8* gxPacketSpace(u8* p,unsigned n){assert(n<sizeof(ring));reserved=n;ring[n]=0xab;return direct?ring:p;}
void gxPacketFinish(u8* p,u8*,unsigned n){if(--interruptAfter==0)g_irqPending=true;assert(n==reserved && ring[n]==0xab);bytes.insert(bytes.end(),p,p+n);}
''' + part('switch/tools/test_stage138_replay.py','struct uint32x4_t','""" + part') + part(hot,'template<unsigned Rows, unsigned Pairs','\n#endif') + part(hot,'static bool plainTile139','\n#endif') + r'''
void dispatch(Ctx& c,u32 a){
    switch(a){
    case 0x7FCC20A4:gridPacket138<8,9>(c);break;
    case 0x7FCC21B4:gridPacket138<4,5>(c);break;
    case 0x7FCC2264:gridPacket138<2,3>(c);break;
    case 0x7FCC22E4:gridPacket138<1,2,false>(c);break;
    default:abort();
    }
}
''' + generated + r'''
int main(){
 std::mt19937 rng(139);
 const u32 state=0x7fdf5e60, tile=0x80020000, table=0x7fdcb5a8;
 auto put=[](u32 a,u32 v){wr32S(nullptr,a,v);};
 auto half=[](u32 a,u32 v){wr16PV(nullptr,a,v);};
 auto* cache=stackPtr(nullptr,state+0x374);
 auto* frame=stackPtr(nullptr,0x80010000-160);
 put(state+0x98,8);put(state+0x9c,0x80070000);put(state+0xa8,0x80080000);
 put(state+0xe4,0x80040000);put(0x80095b60,0x800b0000);
 half(0x80030034,256);
 wr64S(nullptr,0x80099190,0x4330000080000000ull);
 for(unsigned i=0;i<20000;i++){
    Ctx orig{};
    for(auto& x:orig.r)x=rng();
    for(auto& x:orig.f)x=double(int(rng()))/19;
    for(auto& x:orig.ps1)x=double(int(rng()))/23;
    orig.r[1]=0x80010000;orig.r[3]=tile;orig.r[4]=rng();orig.r[5]=0x80030000;
    orig.ca=1;orig.lr=rng();
    u32 x=rng()%256,y=rng()%128,id=rng()%1024;
    put(tile,(rng()%4)<<24);half(tile+4,x);half(tile+6,y);put(tile+8,rng());
    u32 targets[]={0x7fcc20a4,0x7fcc21b4,0x7fcc2264,0x7fcc22e4};
    put(table+4*rd8V(nullptr,tile),targets[i%4]);
    put(0x80080000+4*(x+256*y),id<<16);
    put(0x80040000+id*32+12,rng());half(0x8003047c,rng()%100);
    for(u32 off:{0x75c,0x78c,0x794,0x798,0x79c})put(0x80098a20+off,fbits(float(int(rng()))/1234567));
    const u32 old=((id+(rng()%2))<<16)|(y+(rng()%2));
    st32be(cache,old);memset(frame,0x5a,168);bytes.clear();
    Ctx a=orig;f_7FCC068C_orig(a);
    auto want=bytes;auto stateAfter=ld32be(cache);
    u8 saved[168];memcpy(saved,frame,168);
    st32be(cache,old);memset(frame,0x5a,168);bytes.clear();
    direct=(i&4)!=0;
    Ctx b=orig;assert(plainTile139(b));assert(bytes==want);
    assert(stateAfter==ld32be(cache));assert(!memcmp(saved,frame,168));
    assert(!memcmp(&a,&b,sizeof(Ctx)));
    for(auto addr:{state+0x109,0x800b04f0u,0x80070000+4*(8*y+(x>>5))}){
        put(addr,~0u);bytes.clear();b=orig;
        assert(!plainTile139(b));assert(bytes.empty()&&!memcmp(&b,&orig,sizeof(Ctx)));
        assert(!memcmp(saved,frame,168)&&stateAfter==ld32be(cache));put(addr,0);
    }
 }
 // Stage141. Mirror the generated caller's live inputs at 7FCC0EBC.
 // Compare the entire committed prefix, even when the next tile rejects.
 for(unsigned i=0;i<2000;++i){
    Ctx start{};
    start.r[1]=0x80010000; start.lr=0x7fcc0ed4;
    start.r[27]=state+0xc0; start.r[28]=0x80050000; start.r[30]=0x80030000;
    start.f[31]=float(int(rng()))/32768.f;
    put(start.r[27],tile);half(start.r[28]+4,i&3);
    unsigned nodes=1+rng()%48,stop=std::min(32u,nodes);
    if(i%3 && stop>1)stop=1+rng()%(stop-1);
    for(unsigned j=1;j<=nodes;j++){
        u32 addr=tile+12*j;
        put(addr,((j%4)<<24)|(j==nodes?0:j+1));
        half(addr+4,(i%3==1 && j==stop+1)?0x8000:rng()%128);
        half(addr+6,rng()%64);put(addr+8,rng());
    }
    auto setup=[&](Ctx& c,u32 j){
        c.r[3]=c.r[18]=tile+12*j;
        c.r[4]=i&3;c.r[5]=c.r[30];c.r[6]=c.r[1]+24;c.f[1]=c.f[31];
    };
    Ctx a=start,b=start;
    interruptAfter=-1;direct=i&1;bytes.clear();memset(frame,0x5a,168);st32be(cache,~0u);
    for(unsigned j=1;j<=stop;++j){
        setup(a,j);f_7FCC068C_orig(a);
    }
    auto want=bytes;u8 saved[168];memcpy(saved,frame,168);auto material=ld32be(cache);
    bytes.clear();memset(frame,0x5a,168);st32be(cache,~0u);
    if(i%3==2)interruptAfter=stop;
    setup(b,1);assert(plainTile139(b));continueTiles141(b);g_irqPending=false;
    assert(bytes==want && material==ld32be(cache) && !memcmp(frame,saved,168));
    assert(!memcmp(&a,&b,sizeof(Ctx)));
 }
 puts("2000 chain prefixes matched including interrupts, rejection and 32-node limit");
 puts("20000 tiles matched generated guest code, 60000 rejected before writes");
}
'''
with tempfile.TemporaryDirectory(dir='build-switch/tmp') as tmp:
    path = Path(tmp)/'tile.cpp'
    path.write_text(code)
    exe = path.with_suffix('.exe')
    subprocess.run(['g++','-O2','-ffp-contract=off','-std=c++20',path,'-o',exe],check=True)
    subprocess.run([exe],check=True)
