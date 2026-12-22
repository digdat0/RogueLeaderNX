"""RL-NX Stage 167. Host checks on production text: superseded-reference predicate, array size hints, job hand-off."""
from pathlib import Path
import os, subprocess, tempfile

cp = Path("extern/aurora/lib/gx/command_processor.cpp").read_text(encoding="utf8")
br = Path("src/runtime/gfx/gx_bridge.cpp").read_text(encoding="utf8")
nj = Path("switch/src/native_jobs_switch.cpp").read_text(encoding="utf8")
rv = Path("src/runtime/hle_reverb.cpp").read_text(encoding="utf8")

# 166b: both removed pieces stay removed.
assert "kWorkerSpinTicks" not in nj and "RevSplit166" not in rv

def cut(s, a, b, tail=""):
    i = s.index(a); return s[i:s.index(b, i)] + tail

pred = cut(cp, "        bool superseded=false;", "        fifo::sRefSuperseded=superseded;")
send = cut(br, "struct ArrayBaseHint", "\nu32 compSize(u32 fmt)")
send = send.replace("rl_pm.arrayBytes += size;", "")
worker = cut(nj, "struct Work {", "} // namespace\nextern \"C\" bool rlnxNativeJobsEnabled")
code = r'''
#include <algorithm>
#include <atomic>
#include <cassert>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <mutex>
#include <random>
#include <thread>
#include <vector>
#define __SWITCH__ 1
using u8=uint8_t;using u16=uint16_t;using u32=uint32_t;using u64=uint64_t;
enum { kTagBp=1, kTagDraw=8, kTagGrid=9 };
// ---- 1. a skipped reference must never be the one a reader sees
static bool predicate(const uint8_t* after,const uint8_t* end,uint32_t hdr){
''' + pred + r'''
  return superseded;
}
static void references(){
  std::mt19937 rng(167); size_t skipped=0,total=0;
  const unsigned prims[]={0x80,0x90,0x98,0xA0,0xA8,0xB0,0xB8};
  for(int run=0;run<40000;++run){
    std::vector<uint8_t> s; std::vector<size_t> at;
    const int n=1+rng()%12;
    for(int i=0;i<n;++i){
      const bool draw=rng()%4; const uint32_t op=prims[rng()%7]|(rng()%3), count=rng()%9;
      const uint32_t h=draw?(uint32_t(kTagDraw)<<24|op<<16|count):(uint32_t(kTagBp)<<24|(rng()&0xffffff));
      const uint32_t sz=draw?count*4:4; at.push_back(s.size());
      s.resize(s.size()+(draw?8+sz:8)); std::memcpy(&s[at.back()],&h,4); std::memcpy(&s[at.back()+4],&sz,4);
    }
    auto whole=[](uint32_t op,uint32_t c){ // draw_prim: trunc_vtx_count, minimum count, triangle class
      const uint32_t p=op&0xF8; if(p==0x80)c&=~3u; else if(p==0x90)c-=c%3; else if(p!=0x98&&p!=0xA0)return false; return c>=3; };
    int full=-1,opt=-1,fullFmt=-1; (void)fullFmt;
    for(int i=0;i<n;++i){
      uint32_t h; std::memcpy(&h,&s[at[i]],4);
      if((h>>24)!=kTagDraw){ assert(full==opt); continue; } // state may read or change here
      const uint8_t* after=i+1<n?&s[at[i+1]]:s.data()+s.size();
      const bool skip=predicate(after,s.data()+s.size(),h);
      if(whole(h>>16&255,h&65535)){ ++total; full=i; if(skip)++skipped; else opt=i; }
    }
    assert(full==opt);
  }
  assert(skipped>1000); std::printf("references: %zu of %zu copies skipped, none observable\n",skipped,total);
}
// ---- 2. array sizes: always cover the need, never repeat speculative growth
namespace s136{enum{Pack,Requested,Sent,Resend};inline bool on(int){return true;}template<class T>void add(int,T){}inline void add(int){}}
constexpr u32 kMem1Mapped=0x1800000; static u8 g_ram[1]; static u8* physPtr(u32,u32){return g_ram;}
struct Array{u32 base=0,stride=0,sentSize=0;}; static Array s_arrays[16];
static u64 s_arraySends=0,s_arrayBytes=0; static std::vector<u32> sentLog;
namespace native{bool active(){return true;}void array(u32,const void*,u32 n,bool){sentLog.push_back(n);}}
namespace fifo{bool write_decoded_array(u32,const void*,u32,bool){return true;}void write_u64(u64){}void write_u32(u32){}void write_u8(u8){}}
constexpr u16 GX_AURORA_LOAD_ARRAYBASE=0; static void aur(u16){}
''' + send + r'''
static void arrays(){
  std::mt19937 rng(7); u64 bytes[4]{},want=0; std::map<u32,std::vector<u32>> use;
  for(int i=0;i<60;++i){u32 b=0x1000+i*0x8000; for(int k=1+rng()%5;k--;)use[b].push_back(1+rng()%9000);}
  for(int f=0;f<4;++f)for(auto& [b,needs]:use){
    s_arrays[0]={b,12,0}; u32 top=0;
    for(u32 need:needs){sendArray(0,need); assert(s_arrays[0].sentSize>=need); top=std::max(top,need);}
    if(f==0)want+=(top+255)&~255u;
    for(u32 n:sentLog)bytes[f]+=n; sentLog.clear();
  }
  assert(bytes[1]==want&&bytes[3]==want&&bytes[0]>want);
  std::printf("arrays: first frame %llu B, later frames %llu B (exact demand)\n",(unsigned long long)bytes[0],(unsigned long long)want);
}
// ---- 3. the real worker loop and wake protocol, without the spin, on host threads
struct UEvent{std::mutex m;std::condition_variable c;bool on=false;}; struct Thread{int handle=0;};
static void ueventSignal(UEvent* e){{std::lock_guard l(e->m);e->on=true;}e->c.notify_all();}
static UEvent* waiterForUEvent(UEvent* e){return e;}
static int waitSingle(UEvent* e,uint64_t ns){std::unique_lock l(e->m);bool ok=e->c.wait_for(l,std::chrono::nanoseconds(ns),[&]{return e->on;});e->on=false;return !ok;}
static uint64_t armGetSystemTick(){return std::chrono::steady_clock::now().time_since_epoch().count();}
extern "C" void rlnxNativeThreadStarted(unsigned){}
using RlArrayKernel=void(*)(void*,uint32_t,uint32_t);
''' + worker + r'''
static void jobs(){
  std::thread a(worker,&s_workers[0]),b(worker,&s_workers[1]); std::vector<uint32_t> v(300); std::mt19937 rng(3);
  uint64_t slow=0;
  for(uint32_t n=1;n<=60000;++n){
    const uint32_t len=9+rng()%200;
    struct C{uint32_t* v;uint32_t n;} c{v.data(),n};
    const auto t=armGetSystemTick();
    assert(execute([](void* p,uint32_t i,uint32_t e){auto* c=static_cast<C*>(p);for(;i<e;++i)c->v[i]=c->n;},&c,len,3,true));
    if(armGetSystemTick()-t>40'000'000)++slow; // a lost wake would sit out the 50 ms wait slice
    for(uint32_t i=0;i<len;++i)assert(v[i]==n);
    if(rng()%64==0)std::this_thread::sleep_for(std::chrono::microseconds(rng()%60));
  }
  s_stop=true;for(auto& w:s_workers)ueventSignal(&w.work);a.join();b.join();
  std::printf("jobs: 60000 joined batches, %llu over 40 ms\n",(unsigned long long)slow); assert(slow<=2);
}
int main(int,char** v){switch(*v[1]){case'r':references();break;case'a':arrays();break;default:jobs();}}
'''
gxx = "C:/msys64/ucrt64/bin/g++.exe"
env = dict(os.environ, PATH="C:/msys64/ucrt64/bin;" + os.environ["PATH"])
with tempfile.TemporaryDirectory() as d:
    p = Path(d); (p / "t.cpp").write_text(code, encoding="utf8")
    subprocess.run([gxx, "-std=gnu++20", "-O2", "-w", "-pthread", str(p / "t.cpp"), "-o", str(p / "t.exe")], check=True, env=env)
    running = [subprocess.Popen([str(p / "t.exe"), k], env=env) for k in "raj"]
    assert not any([r.wait(timeout=55) for r in running])
print("Stage 167 host checks passed")
