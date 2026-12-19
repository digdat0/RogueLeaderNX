"""Replay the production bridge admission and NEON array peaks with a mock queue."""
from pathlib import Path
import subprocess
import tempfile

s = Path('src/runtime/gfx/gx_bridge.cpp').read_text()
start = s.index('extern "C" bool rlnxGridRun(')
code = r'''
#include "src/runtime/hw/grid_run.h"
#include <algorithm>
#include <array>
#include <cassert>
#include <cstdio>
#include <cstring>
#include <random>
#include <span>
#include <vector>
using u8=uint8_t;using u16=uint16_t;using u32=uint32_t;
using V=std::array<u16,8>;using Half=std::array<u16,4>;
V vdupq_n_u16(unsigned){return {};}
V vld1q_u8(const u8* p){V v;memcpy(v.data(),p,16);return v;}
V vrev16q_u8(V v){for(auto& x:v)x=__builtin_bswap16(x);return v;}
V vreinterpretq_u16_u8(V v){return v;}
V vmaxq_u16(V a,V b){for(int i=0;i<8;i++)a[i]=std::max(a[i],b[i]);return a;}
Half vget_low_u16(V a){return {a[0],a[1],a[2],a[3]};}
Half vget_high_u16(V a){return {a[4],a[5],a[6],a[7]};}
Half vmax_u16(Half a,Half b){for(int i=0;i<4;i++)a[i]=std::max(a[i],b[i]);return a;}
void vst1_u16(u16* dst,Half a){memcpy(dst,a.data(),8);}
struct Layout {unsigned stride=8,count=4,posType=3;
 struct Ref {unsigned offset,bytes,count,array;};
 Ref refs[4]={{0,2,1,0},{2,2,1,1},{4,2,1,2},{6,2,1,4}};
};
struct {bool valid;std::array<u32,5> registers;Layout layout;} s_arrayLayouts[1];
struct {unsigned base,stride,sentSize;} s_arrays[5];
void decodeArrayLayout(Layout&,std::array<u32,5>){ }
bool s_inFrame=true,s_projKnown=true,s_dumpAtTb,s_dump,s_seamPending,s_drawListOn,s_statsOn,
 s_boundsOn,s_menuTiling,s_screenSpaceWindow,s_screenSpaceAllWindow,s_fillWindow;
uint64_t s_dumpFrame=~0ull;
struct {bool fastDrawOk=true,natActive=true;} s_onCmdFlags;
unsigned s_xfProj[7],s_vcdLo,s_vcdHi,s_vatA[1],s_vatB[1],s_vatC[1],s_texLastFrame,s_frames,
 s_texDirtyMask,s_frameDraws;
constexpr unsigned kMem1Mapped=1<<24;
void ensureOnCmdFlags(){}
bool rlnxGxScheduledActive(){return true;}
bool cinematicSkip(){return false;}
bool rlnxNativeSceneActive(){return false;}
struct {unsigned draws;} rl_pm;
namespace s136 {enum {StateReject,LayoutReject,Runs,Batched};void note138(int,unsigned=1){}}
unsigned jobs,sends,commands,finishes,textures;
void sendArray(unsigned i,unsigned n){++sends;s_arrays[i].sentSize=n;}
void prepareTextures(){++textures;}
namespace native {
void source_commands(unsigned n){commands+=n;}
void grid_strips(std::span<const u8> src,unsigned n,unsigned v){
 auto run=rlnx::grid::scan(src.data(),src.size());
 assert(n==run.rows && v==run.vertices && src.size()==run.bytes);
 ++jobs;
}
}
namespace fifo {void finish_draw(){++finishes;}}
''' + s[start:s.index('\n#endif',start)] + r'''
int main(){
 std::mt19937 rng(139);
 for(int t=0;t<5000;++t){
    std::vector<u8> packet;
    unsigned peaks[4]={};
    unsigned rows=1+rng()%16;
    for(unsigned i=0;i<rows;++i){
        const unsigned sizes[]={4,6,10,18};
        const unsigned n=sizes[rng()%4];
        packet.push_back(0x98);packet.push_back(0);packet.push_back(n);
        for(unsigned j=0;j<n;++j)for(unsigned k=0;k<4;++k){
            unsigned x=rng()&65535;
            packet.push_back(x>>8);packet.push_back(x);peaks[k]=std::max(peaks[k],x);
        }
    }
    const auto run=rlnx::grid::scan(packet.data(),packet.size());
    auto go=[&](){return rlnxGridRun(packet.data(),run);};
    for(auto& a:s_arrays){a.base=1024;a.sentSize=0;a.stride=rng()%65;}
    s_texDirtyMask=1;
    jobs=sends=commands=finishes=textures=rl_pm.draws=s_frameDraws=0;
    s_xfProj[6]=1;assert(!go());s_xfProj[6]=0;
    s_arrays[4].base=kMem1Mapped-1;assert(!go());s_arrays[4].base=1024;
    auto& ref=s_arrayLayouts[0].layout.refs[1];ref.count=3;assert(!go());ref.count=1;
    s_vcdLo=3<<11;s_vatA[0]=1<<9;assert(!go());s_vatA[0]=0;
    assert(!(jobs|sends|finishes|commands|textures|rl_pm.draws|s_frameDraws));
    assert(go());assert(jobs==1 && sends==4 && commands==rows && rl_pm.draws==rows);
    for(unsigned k=0;k<4;++k){
        auto a=s_arrays[k==3?4:k];
        assert(a.sentSize==(peaks[k]+1)*(a.stride?a.stride:16)+16);
    }
    s_texDirtyMask=0;assert(go());
    assert(sends==4 && jobs==2 && finishes==2 && textures==1 && s_frameDraws==2*rows);
 }
 puts("5000 bridge runs passed, four independent array peaks, guards and repeat sends");
}
'''
with tempfile.TemporaryDirectory(dir='build-switch/tmp') as tmp:
    path = Path(tmp)/'bridge.cpp'
    path.write_text(code)
    exe = path.with_suffix('.exe')
    subprocess.run(['g++','-I.','-std=c++20','-O2',path,'-o',exe],check=True)
    subprocess.run([exe],check=True)
