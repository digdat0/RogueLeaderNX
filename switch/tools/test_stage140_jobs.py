"""Exercise production pending-state encoder, job ownership and ordering on host."""
import subprocess
import tempfile
from pathlib import Path

src = Path("extern/aurora/lib/gx/command_processor.cpp").read_text()
start = src.index("namespace {\nconstexpr uint32_t kPendingStateCap")
jobs = src[start:src.index("void tlut(", start)]
# Provide the prior fused-only control in this host harness, without a runtime flag.
jobs = jobs.replace("if (bytes.empty() || bytes.size()>128", "if (!compact || bytes.empty() || bytes.size()>128")
code = r"""
#include <cassert>
#include <vector>
#include <cstdio>
#include "extern/aurora/lib/gx/native_jobs.hpp"
#include "switch/deko/stage136.h"
#define __SWITCH__ 1
namespace s136 { std::atomic<bool> flags[FlagCount]; }
namespace aurora::gx::fifo {
namespace detail {
uint8_t buf[2*1024*1024];
uint8_t* sBufferData=buf;
uint32_t sBufferSize=0, sBufferCapacity=sizeof(buf), sNextPublishOffset=512;
bool sNativeQueueFast=true;
uint64_t sNativeQueued=0;
thread_local bool sNativeOwner=false;
}
void publish() noexcept;
uint8_t* reserve_native_slow(uint32_t size) {
  publish();
  assert(size<=sizeof(detail::buf));
  detail::sBufferSize=size;
  return detail::buf;
}
}
namespace aurora::gx::native {
bool compact=false;
std::vector<uint64_t> trace;
namespace immediate {
template<class... T> void event(T... v){ (trace.push_back(uint64_t(v)),...); }
void bp(uint32_t v){event(1,v);}
void cp(uint8_t r,uint32_t v){event(2,r,v);}
void xf(uint16_t a,std::span<const uint8_t> words){
  event(3,a,words.size());for(auto b:words)event(b);
}
void indexed_xf(uint32_t s,uint32_t i,uint16_t a,uint16_t n){event(4,s,i,a,n);}
void invalidate_vertices(){event(5);}
void array(uint32_t n,const void* ptr,uint32_t size,bool le){event(6,n,uintptr_t(ptr),size,le);}
void texture(uint8_t m,const void* p,uint32_t w,uint32_t h,uint32_t f,uint32_t t,bool b,uint32_t i,uint32_t v){
  event(7,m,uintptr_t(p),w,h,f,t,b,i,v);
}
void draw(uint8_t op,uint16_t n,std::span<const uint8_t> verts){
  event(8,op,n,verts.size());for(auto b:verts)event(b);
}
}
void replay_grid141(const uint8_t* p,uint32_t rows,uint32_t vertices) {
  immediate::event(10,rows,vertices);
  for(unsigned j=0;j<3*rows+8*vertices;j++) immediate::event(p[j]);
}
""" + jobs + r"""
}
namespace aurora::gx::fifo {
void publish() noexcept {
  using namespace detail;
  native::flush_pending();
  sNativeOwner=true;
  for(unsigned pos=0;pos<sBufferSize;){
    NativeJob h;
    memcpy(&h,buf+pos,sizeof(h));
    assert(h.bytes && pos+h.bytes<=sBufferSize);
    auto* capture=buf+pos+sizeof(h);
    auto* a=capture+h.captureBytes;
    h.run(capture,a,a+h.firstBytes);
    pos+=h.bytes;
  }
  sNativeOwner=false;
  sBufferSize=0;
}
}
using namespace aurora::gx;
unsigned run(bool enabled,bool queued,bool pack=true) {
  native::compact=pack;
  using namespace native;
  using namespace fifo::detail;
  s136::flags[s136::Stage138]=enabled;
  sNativeQueueFast=queued;
  sNativeQueued=0;
  trace.clear();
  static uint8_t data[1300];
  for(unsigned i=0;i<10000;i++){
    memset(data,i,sizeof(data));
    bp(i);cp(i,i+1);xf(i,{data,i%127});
    indexed_xf(i%8,i,i+1,i+2);
    invalidate_vertices();array(i%12,data,i,i&1);
    texture(i%8,data,1,2,3,4,i&1,5,i);
    if(i%11==0)flush_pending();
    if(i%13==0)xf(i,{data,1300});
    if(i%200==0)for(int j=0;j<1100;++j)bp(j);
    if(i%3==0)draw(0x98,4,{data,32});
    else if(i%3==1)draw(0x91,5,{data,1+i%140});
    else submit_geometry([i](const uint8_t*,const uint8_t*){
      immediate::event(9,i,0);
    },{},2);
    if(i%4!=0){
      std::span<const uint8_t> grid{data,35};
      if(!pack141(kTagGrid,1,4,grid))
        submit_geometry([](const uint8_t* p,const uint8_t*){replay_grid141(p,1,4);},grid,1);
    }
    memset(data,0xa5,sizeof(data));
    if(i%101==0)fifo::publish();
  }
  fifo::publish();
  assert(!sPendingStateBytes);
  return sNativeQueued;
}
int main(){
  assert(!run(false,false));
  auto ref=native::trace;
  unsigned old=run(false,true);assert(native::trace==ref);
  unsigned prior=run(true,true,false);assert(native::trace==ref);
  unsigned n=0;
  for(unsigned i=s136::FusedDraw;i<=s136::FusedMesh;i++)n+=s136::totals138[i].local;
  assert(n>8000 && old-prior==n);
  unsigned fused=run(true,true);assert(native::trace==ref && fused<prior);
  assert(s136::totals138[s136::PackedGrid].local==7500);
  assert(s136::totals138[s136::PackedDraw].local>6000);
  // Force slow reserve while state and geometry are pending.
  fifo::detail::sBufferCapacity=128;
  assert(run(true,true)==fused && native::trace==ref);
  printf("10000 ordered sequences, %u unfused -> %u Stage140 -> %u Stage141 jobs, including forced drains and payload reuse\n",old,prior,fused);
}
"""
with tempfile.TemporaryDirectory(dir="build-switch/tmp") as tmp:
    path = Path(tmp) / "jobs.cpp"
    path.write_text(code)
    exe = path.with_suffix(".exe")
    subprocess.run(["g++", "-I.", "-std=c++20", "-O2", path, "-o", exe], check=True)
    subprocess.run([exe], check=True)
