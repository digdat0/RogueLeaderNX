"""RL-NX Stage 168. Host checks on production text: the bridge's reference marks and the raw NBT copy."""
from pathlib import Path
import os, subprocess, tempfile

cp = Path("extern/aurora/lib/gx/command_processor.cpp").read_text(encoding="utf8")
def cut(s, a, b, tail=""):
    i = s.index(a); return s[i:s.index(b, i)] + tail
marks = cut(cp, "constexpr uint32_t kRefSupersededBit", "enum PendingTag")
reserve = cut(cp, "static inline uint8_t* reserve_pending", "#ifdef __SWITCH__")
pack = cut(cp, "static bool pack141(", "#endif")
# RL-NX (Stage175): bp() drops repeated writes; the filter is compiled and exercised with it
# RL-NX (Stage190): the table of sent registers and its rules live in native_translator.hpp now
hdr = Path("extern/aurora/lib/gx/native_translator.hpp").read_text(encoding="utf-8")
sent = "constexpr uint32_t XfRegCount = 0x58;\n" + cut(hdr, "constexpr uint32_t kXfRegs190", "uint32_t pending_bytes()") \
    .replace("extern SentState sSent;", "SentState sSent;").replace("extern uint64_t sDropped175[4];", "uint64_t sDropped175[4]{};") \
    .replace("extern const bool sRepeatLive;", "") + cut(cp, "const bool sDropOn175", "void check_dropped(")
drop = cut(cp, "static inline void drop_repeat(", "void bp(uint32_t v) {")
bp = cut(cp, "void bp(uint32_t v) {\n  if (sPending", "void cp(uint8_t reg")
bp = sent + drop + bp
draw = cut(cp, "void draw(uint8_t op, uint16_t count, std::span<const uint8_t> vertices) {\n#ifdef", "void indexed_xf(uint32_t slot, uint32_t index, uint16_t dstAddr")
grid = cut(cp, "void grid_strips(", "#endif\nvoid mesh(")
submit = cut(cp, "template<class F>\nstatic inline void submit_geometry", "static inline uint8_t* reserve_pending")
flush = cut(cp, "void flush_pending() {", "// Use the existing two owned payloads.")
comp = cut(cp, "float read_component(", "// Where a vertex format keeps its position")
raw = cut(cp, "struct NbtRaw {", "void note_nbt(GXVtxFmt")
trunc = cut(cp, "static u16 trunc_vtx_count" if "static u16 trunc_vtx_count" in cp else "u16 trunc_vtx_count", "\n}\n", "\n}\n")
# zfreeze has exactly one writer, and it is BP register 0 bit 19
regs = Path("extern/aurora/lib/gx/regs.cpp").read_text(encoding="utf8")
allsrc = "".join(p.read_text(encoding="utf8", errors="replace") for p in Path("extern/aurora/lib").rglob("*.cpp"))
import re
w = re.findall(r"^.*\bzFreeze\s*=[^=].*$", allsrc, re.M)
assert [x.strip() for x in w if "g_gxState" in x or "state.zFreeze =" in x] == ["g_gxState.zFreeze = reg_get(value, 1, 19) != 0;"], w
# the reference triangle has no reader but update_zfreeze_plane, called only with zfreeze on
assert cp.count("update_zfreeze_plane();") == 1 and "if (g_gxState.zFreeze) {\n    update_zfreeze_plane();" in cp.replace("\r\n", "\n")

code = r'''
#include <bit>
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <functional>
#include <random>
#include <span>
#include <vector>
#include "extern/aurora/lib/gx/tile_packet.hpp"
#define __SWITCH__ 1
#define __aarch64_test__ 1
using u8=uint8_t;using s8=int8_t;using u16=uint16_t;using s16=int16_t;using u32=uint32_t;using s32=int32_t;using u64=uint64_t;
enum GXCompType{GX_U8=0,GX_S8=1,GX_U16=2,GX_S16=3,GX_F32=4};
enum GXPrimitive{GX_QUADS=0x80,GX_TRIANGLES=0x90,GX_TRIANGLESTRIP=0x98,GX_TRIANGLEFAN=0xA0,GX_LINES=0xA8,GX_LINESTRIP=0xB0,GX_POINTS=0xB8};
template<class T>struct Vec4{T m[4];};
namespace s136{enum Event138{PackedGrid,PackedDraw,FusedDraw};enum{Stage138};inline bool on(int){return true;}inline void note138(int,int=1){}}
enum PendingTag : uint8_t {kTagBp=1,kTagCp=2,kTagXf=3,kTagDraw=8,kTagGrid=9,kTagTiles=10,kTagCheck=11};
constexpr uint32_t kPendingStateCap=8192u; alignas(8) uint8_t sPendingState[kPendingStateCap]; uint32_t sPendingStateBytes=0;
''' + marks + r'''
// ---- a consumer that keeps both books: the exact reference and the one the marks leave
struct Model{ bool z=false; int full=-1,opt=-1; long reads=0,kept=0,skipped=0; } M; static std::vector<uint8_t> sent; static int serial=0;
''' + trunc + r'''
static void consumeDraw(uint8_t op,uint16_t count,const uint8_t* p,bool superseded,bool grid){
  int id=-2; std::memcpy(&id,p+(grid?3:0),4);
  if(M.z){ // update_zfreeze_plane: the reader
    ++M.reads; if(M.full!=M.opt){std::printf("reader sees %d, exact is %d\n",M.opt,M.full);std::abort();} return; }
  const auto prim=static_cast<GXPrimitive>(grid?0x98:(op&0xF8));
  if(prim>=GX_LINES)return;
  if(!grid&&trunc_vtx_count(prim,count)<3)return;
  M.full=id; if(superseded)++M.skipped; else{M.opt=id;++M.kept;}
}
static void apply_pending(const uint8_t* p,uint32_t n){
  const uint8_t* e=p+n;
  while(p<e){ uint32_t h,v; std::memcpy(&h,p,4); std::memcpy(&v,p+4,4); const auto tag=h>>24;
    if(tag==kTagBp){ if((v>>24)==0)M.z=(v>>19)&1; p+=8; }
    else if(tag==kTagDraw||tag==kTagGrid){ const bool s=v&kRefSupersededBit; v&=~kRefSupersededBit; consumeDraw(uint8_t(h>>16),uint16_t(h),p+8,s,tag==kTagGrid); p+=8+((v+3)&~3u); }
    else p+=8; }
  assert(p==e);
}
namespace fifo{ static bool q=true; bool native_queue_enabled(){return q;} bool native_owner(){return false;}
template<class F>void submit_native(F f,std::span<const uint8_t> a={},std::span<const uint8_t> b={}){ std::vector<uint8_t> x(a.begin(),a.end()),y(b.begin(),b.end()); f(x.data(),y.data()); } }
namespace immediate{ void draw(uint8_t op,uint16_t c,std::span<const uint8_t> v){consumeDraw(op,c,v.data(),false,false);} void bp(uint32_t v){if((v>>24)==0)M.z=(v>>19)&1;} }
static void replay_grid141(const uint8_t* p,uint32_t rows,uint32_t v,bool s=false){consumeDraw(0,0,p,s,true);}
static void replay_tiles173(const uint8_t*,bool=false){std::abort();} // RL-NX (Stage173): tile packets have their own test (test_stage173.py)
''' + flush + submit + reserve + pack + bp + draw + grid + r'''
static void references(){
  std::mt19937 rng(168); const unsigned prims[]={0x80,0x90,0x98,0xA0,0xA8,0xB0,0xB8}; std::vector<uint8_t> b(4096);
  for(long i=0;i<6'000'000;++i){
    const unsigned k=rng()%64;
    if(k<30){ const uint8_t op=prims[rng()%7]|(rng()&7); const uint16_t c=rng()%4?4+rng()%8:rng()%5; const unsigned st=rng()%16?8:40; ++serial; std::memcpy(b.data(),&serial,4); if(c)draw(op,c,{b.data(),size_t(c)*st}); }
    else if(k<40){ const unsigned rows=1+rng()%8,n=3+rng()%8; ++serial; b[2]=n; std::memcpy(b.data()+3,&serial,4); grid_strips({b.data(),size_t(rows)*(3+n*8)},rows,rows*n); }
    else if(k<44)bp((rng()%3?0u:1u<<19)|(rng()&0x7ffffu));             // GenMode, zfreeze off or on
    else if(k<45)bp(0xFE000000u|(rng()&0xffffffu));
    else if(k<63)bp(((1+rng()%0xF0)<<24)|(rng()&0xffffffu));
    else if(rng()%8==0)flush_pending();
  }
  flush_pending(); assert(sPendingRef==0);
  assert(M.reads>100000&&M.skipped>M.kept); std::printf("references: %ld readers exact, %ld kept, %ld skipped\n",M.reads,M.kept,M.skipped);
}
// ---- raw NBT bytes converted late equal floats converted at the draw
static uint64_t sTotals168[10]; static struct{ Vec4<float> nbtCache[2]{}; u32 nbtCacheGen=0; } g_gxState;
''' + comp + raw + r'''
static void nbt(){
  std::mt19937 rng(5); long n=0;
  for(int type=0;type<5;++type)for(int frac=0;frac<16;++frac)for(int le=0;le<2;++le)for(int k=0;k<200;++k){
    const u32 size=type<2?1:type<4?2:4; u8 src[24]; for(auto& x:src)x=rng(); const u8* b=src; const u8* t=src+12;
    float want[6]; for(int j=0;j<3;++j){want[j]=read_component(b+j*size,GXCompType(type),frac,le);want[3+j]=read_component(t+j*size,GXCompType(type),frac,le);}
    sNbtRaw={true,GXCompType(type),u8(frac),u8(size),bool(le)}; copy_nbt_raw(sNbtRaw.raw,b,size); copy_nbt_raw(sNbtRaw.raw+12,t,size); std::memset(src,0,24);
    flush_nbt(); assert(!sNbtRaw.pending); const u32 g=g_gxState.nbtCacheGen; flush_nbt(); assert(g==g_gxState.nbtCacheGen);
    for(int j=0;j<3;++j)assert(!std::memcmp(&want[j],&g_gxState.nbtCache[0].m[j],4)&&!std::memcmp(&want[3+j],&g_gxState.nbtCache[1].m[j],4)); ++n;
  }
  std::printf("nbt: %ld conversions bit-exact\n",n);
}
// RL-NX (Stage186): a terrain packet changes texture addresses behind bp(); writing the old address again is then no repeat
static void tile_address(){
  const uint32_t a=0x94086340u,b=0x94012345u; struct{rlnx::tiles::Header h;rlnx::tiles::Texture t[2];rlnx::tiles::Tile q[2];} k{};
  k.h.op=rlnx::tiles::kOpcode; k.h.groups=2; k.h.tiles=2; k.t[0].count=k.t[1].count=1; k.t[1].bp=b;
  bp(a); bp(a); sPendingStateBytes=0; bp(a); assert(sPendingStateBytes==0);                        // a real repeat goes
  tiles({reinterpret_cast<const uint8_t*>(&k),sizeof k}); sPendingStateBytes=0; sPendingRef=0;
  bp(b); assert(sPendingStateBytes==0); bp(a); assert(sPendingStateBytes!=0); sPendingStateBytes=0; std::printf("tile address: kept\n");
}
int main(int,char** v){ if(*v[1]=='r')references(); else{tile_address(); nbt();} }
'''
gxx = "C:/msys64/ucrt64/bin/g++.exe"
env = dict(os.environ, PATH="C:/msys64/ucrt64/bin;" + os.environ["PATH"])
with tempfile.TemporaryDirectory() as d:
    p = Path(d); (p / "t.cpp").write_text(code, encoding="utf8")
    subprocess.run([gxx, "-std=gnu++20", "-O2", "-w", "-I.", str(p / "t.cpp"), "-o", str(p / "t.exe")], check=True, env=env)
    running = [subprocess.Popen([str(p / "t.exe"), k], env=env) for k in "rn"]
    assert not any([r.wait(timeout=55) for r in running])
print("Stage 168 host checks passed")
