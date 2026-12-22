"""RL-NX Stage 167. Collision native 7FCA8114 against its translated original on random boxes and rays, hits included.

Reads the original from build-switch/gen at run time, so no game code is kept here. The attract demo never reaches this
function and a scripted flight reaches it only by luck; Ryujinx's oracle compares it in the game itself."""
from pathlib import Path
import os, re, subprocess, tempfile

GEN = Path("build-switch/gen")
hle = Path("src/runtime/hle_model_spine.cpp").read_text(encoding="utf8")
gen = {}
def body(start, text):
    i = text.index(start); return text[i:text.index("\n}\n", i) + 3]
def find(rx):
    for p in sorted(GEN.glob("code_*.cpp")):
        t = gen.setdefault(p, p.read_text(encoding="utf8"))
        m = re.search(rx, t, re.M)
        if m: return body(m[0], t)
    raise SystemExit("not in build-switch/gen: " + rx)
orig = find(r"^(RT_HOT_TEXT )?void f_7FCA8114_orig\(Ctx& __restrict c\) \{$")
sweep = find(r"^(RT_HOT_TEXT )?u32 f_7FCA7980_reg\(Ctx& __restrict c,.*\{$")
native = body("void hle_CollisionBoxSweepHot(Ctx& c) {", hle)
code = r'''
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <random>
#include <vector>
using u8=uint8_t;using u16=uint16_t;using u32=uint32_t;using u64=uint64_t;using s8=int8_t;using s32=int32_t;using s64=int64_t;
#define RT_HOT_TEXT
#define RT_WATCHING() false
static const bool g_trace=false, g_irqPending=false;
struct Ctx{u32 r[32];double f[32],ps1[32];u32 cr[8];u32 lr,ctr,ca,gqr[8];};
static void traceEnter(Ctx&,u32){}
template<class...A> static void safepoint(A&&...){}
static std::vector<u8> ram(1u<<20);
static u8* memBase(){return ram.data();}
static u8* at(u32 a){ if(a<0x80000000u||a>=0x80100000u-8u){printf("address %08X\n",a);exit(2);} return ram.data()+(a-0x80000000u); }
static u32 rd32F(u8*,u32 a){u32 v;memcpy(&v,at(a),4);return __builtin_bswap32(v);}
static void wr32F(u8*,u32 a,u32 v){v=__builtin_bswap32(v);memcpy(at(a),&v,4);}
static u64 rd64S(u8*,u32 a){u64 v;memcpy(&v,at(a),8);return __builtin_bswap64(v);}
static void wr64S(u8*,u32 a,u64 v){v=__builtin_bswap64(v);memcpy(at(a),&v,8);}
#define rd32S rd32F
#define wr32S wr32F
static u8* stackPtr(u8*,u32 a){return at(a);}
static u32 ld32be(const u8* p){u32 v;memcpy(&v,p,4);return __builtin_bswap32(v);}
static void st32be(u8* p,u32 v){v=__builtin_bswap32(v);memcpy(p,&v,4);}
static u32 fbits(float f){u32 v;memcpy(&v,&f,4);return v;}
static float bflt(u32 v){float f;memcpy(&f,&v,4);return f;}
static u64 dbits(double d){u64 v;memcpy(&v,&d,8);return v;}
static double bdbl(u64 v){double d;memcpy(&d,&v,8);return d;}
static double s2d(u32 x){return double(bflt(x));}
static u32 d2s(double d){return fbits(float(d));}
static float fneg_(float v){return bflt(fbits(v)^0x80000000u);}
static float fmaF(float a,float b,float c){return std::fmaf(a,b,c);}
static u8 fcmpvFN(float a,float b){return a<b?8:a>b?4:a==b?2:1;}
static u8 crS(s32 a,s32 b,u32 so){return u8((a<b?8:a>b?4:2)|so);}
static u32 rotl(u32 v,u32 n){n&=31;return n?(v<<n)|(v>>(32-n)):v;}
struct PsPairF{float a,b;};
static PsPairF psqLdF(Ctx&,u8* M,u32 a,bool w,u32){return{bflt(rd32F(M,a)),w?1.f:bflt(rd32F(M,a+4))};}
static void psqStF(Ctx&,u8* M,u32 a,bool w,u32,float x,float y){wr32F(M,a,fbits(x));if(!w)wr32F(M,a+4,fbits(y));}
// Shared callees: both sides call the same ones, so simple stand-ins (square root, normalize) are enough.
static u32 f_7FC8E954_reg(Ctx& c,double v){c.f[1]=double(std::sqrt(float(v)));return c.r[3];}
static void f_7FC90D50(Ctx& c){float v[3];for(int i=0;i<3;++i)v[i]=bflt(rd32F(0,c.r[3]+4*i));
  float n=std::sqrt(v[0]*v[0]+v[1]*v[1]+v[2]*v[2]);if(n>0)for(int i=0;i<3;++i)wr32F(0,c.r[3]+4*i,fbits(v[i]/n));}
u32 f_7FCA7980_reg(Ctx& __restrict c,u32,u32,u32,u32,u32,u32,float,float);
void f_7FCA8114_orig(Ctx& __restrict c);
''' + sweep + orig + native + r'''
int main(){
  std::mt19937 rng(167); auto U=[&](float a,float b){return a+(b-a)*float(rng()%100001)/100000.f;};
  const u32 SP=0x800ABA58u,O=0x80010000u,D=0x80010020u,LO=0x80010040u,HI=0x80010060u,OUT=0x80010100u;
  for(auto& b:ram)b=u8(rng());
  wr32F(0,0x80098FE4u,0);wr32F(0,0x80098FECu,fbits(1.f));wr32F(0,0x80098FF0u,fbits(.5f));wr32F(0,0x80098FF4u,fbits(-1.f));
  size_t hits=0,axis[3]={},bad=0;const int N=3000000;std::vector<u8> before(ram),a;
  std::vector<u8> page(0x200);
  for(int n=0;n<N;++n){
    const bool grid=rng()%4==0;const float s=grid?1.f:U(.1f,50.f);
    float o[3],d[3],lo[3],hi[3],len=0;
    for(int i=0;i<3;++i){ if(grid){o[i]=float(int(rng()%13)-6);lo[i]=float(int(rng()%7)-5);hi[i]=lo[i]+float(rng()%6);d[i]=float(int(rng()%3)-1);}
      else{lo[i]=U(-3,0)*s;hi[i]=lo[i]+U(0,4)*s;o[i]=U(-6,6)*s;d[i]=rng()%8?U(lo[i],hi[i])-o[i]:0.f;} len+=d[i]*d[i]; }
    len=std::sqrt(len);if(!grid&&len>0)for(auto& x:d)x/=len;
    if(rng()%5000==0)d[rng()%3]=bflt(0x7FC00000u);
    const float L=grid?float(1+rng()%9):len*U(.3f,1.6f),R=grid?float(rng()%3):U(0,1.5f)*s;
    for(int i=0;i<3;++i){wr32F(0,O+4*i,fbits(o[i]));wr32F(0,D+4*i,fbits(d[i]));wr32F(0,LO+4*i,fbits(lo[i]));wr32F(0,HI+4*i,fbits(hi[i]));}
    for(int i=0;i<16;++i)wr32F(0,OUT+4*i,0xDEAD0000u+i);
    Ctx c;memset(&c,0,sizeof c);for(int i=0;i<32;++i){c.r[i]=0x1000u+i;c.f[i]=i+.5;c.ps1[i]=i+.25;}
    c.r[1]=SP;c.r[3]=O;c.r[4]=D;c.r[5]=LO;c.r[6]=HI;c.r[7]=OUT;c.f[1]=L;c.f[2]=R;c.lr=0x7FCA5380u;
    u8 in[0x80];memcpy(in,at(OUT),0x40);Ctx x=c,y=c;u8 ra[0x40];
    f_7FCA8114_orig(x);memcpy(ra,at(OUT),0x40);memcpy(at(OUT),in,0x40);
    hle_CollisionBoxSweepHot(y);
    bool same=x.r[3]==y.r[3]&&x.r[1]==y.r[1]&&x.lr==y.lr&&!memcmp(ra,at(OUT),0x40);
    for(int i=14;i<32;++i)same=same&&x.r[i]==y.r[i]&&!memcmp(&x.f[i],&y.f[i],8);
    if(x.r[3]&255){++hits;float nx[3];for(int i=0;i<3;++i){nx[i]=bflt(ld32be(ra+0x24+4*i));if(std::fabs(nx[i])==1.f)++axis[i];}}
    if(!same&&bad++<5){printf("DIFF %d r3=%08X/%08X lr=%08X/%08X\n",n,x.r[3],y.r[3],x.lr,y.lr);
      for(int i=0;i<16;++i)if(ld32be(ra+4*i)!=rd32F(0,OUT+4*i))printf("  +%02X %08X/%08X\n",4*i,ld32be(ra+4*i),rd32F(0,OUT+4*i));}
  }
  // Nothing outside the argument block, the result and the dead stack below SP (plus the LR word at SP+4) may change.
  size_t stray=0;for(u32 i=0;i<ram.size();++i){u32 g=0x80000000u+i;if(ram[i]!=before[i]&&!(g>=O&&g<OUT+0x40)&&!(g>=SP-0x400&&g<SP)&&!(g>=SP+4&&g<SP+8))++stray;}
  printf("%d calls, %zu hits (axis-aligned normals x/y/z %zu/%zu/%zu), %zu differ, %zu stray bytes\n",N,hits,axis[0],axis[1],axis[2],bad,stray);
  return bad||stray||hits<100000;
}
'''
with tempfile.TemporaryDirectory() as t:
    src, exe = Path(t, "c.cpp"), Path(t, "c.exe"); src.write_text(code, encoding="utf8")
    os.environ["PATH"] = r"C:\msys64\ucrt64\bin;" + os.environ["PATH"]; env = None
    subprocess.run(["C:/msys64/ucrt64/bin/g++.exe", "-std=c++20", "-O2", "-ffp-contract=off", "-fpermissive", "-w", str(src), "-o", str(exe)], check=True, env=env)
    r = subprocess.run([str(exe)], env=env, timeout=100)
print("PASS" if r.returncode == 0 else "FAIL"); raise SystemExit(r.returncode)
