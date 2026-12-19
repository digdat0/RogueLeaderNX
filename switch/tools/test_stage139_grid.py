"""Exercise production strip scanner and renderer append against a scalar reference."""
from pathlib import Path
import subprocess
import tempfile

source = Path("extern/aurora/lib/gx/command_processor.cpp").read_text()
idx = source[source.index("u32 write_idx_direct("):source.index("  if (prim == GX_QUADS) {",source.index("u32 write_idx_direct("))]
append = source[source.index("static bool append_grid("):source.index("\n}\n#endif",source.index("static bool append_grid("))+2]
recording = Path("extern/aurora/lib/gfx/recording.cpp").read_text()
reserve = recording[recording.index("uint8_t* append_grid_vertices("):recording.index("Range push_indices(const uint8_t* data,")]
code = r'''
#include "src/runtime/hw/grid_run.h"
#include <cassert>
#include <cstdio>
#include <cstring>
#include <vector>
#include <random>
using u8=uint8_t; using u16=uint16_t; using u32=uint32_t;
using GXPrimitive=int; using GXVtxFmt=int;
enum { GX_VA_POS,GX_VA_NRM,GX_NRM_XYZ,GX_NONE,GX_INDEX16,GX_TRIANGLESTRIP,GX_TRIANGLEFAN,
       GX_CULL_ALL,GX_ORTHOGRAPHIC };
struct DrawData {
  struct Range {u32 offset,size;};
  Range idxRange,vertRange;
  u32 vtxCount,indexCount,instanceCount;
} draw;
struct State {
 unsigned dirty,zFreeze,fillScreen,projType,cullMode,lastVtxFmt,lastVtxSize,vtxDesc[2];
 struct {struct {unsigned cnt;} attrs[2];} vtxFmts[1];
 struct {DrawData::Range cachedRange;unsigned size;} arrays[2];
} g_gxState;
struct {unsigned lastDrawFmt,lineMode;} sDrawCache;
bool room=true, reserve=true;
bool reads_nbt_cache(int){return false;}
bool rlnxNativeSceneActive(){return false;}
unsigned indexed_attr_mask(State&){return 3;}
u8 last[24];
void note_zfreeze_reference(int,const u8* p,unsigned){memcpy(last,p,24);}
#define CHECK(a,...) assert(a)
namespace gfx {
using Range=DrawData::Range;
std::vector<u16> indices;
std::vector<u8> verts;
unsigned merged;
template<class T>T* get_last_draw_command(){return &draw;}
bool frame_has_room(size_t,size_t,size_t,size_t){return room;}
u8* reserve_indices(size_t n,int,Range& ix){
 if(!reserve)return nullptr;
 ix={draw.idxRange.offset+draw.idxRange.size,unsigned(n)};
 indices.resize(n/2);return reinterpret_cast<u8*>(indices.data());
}
struct Frame {
 struct Buffer {
    bool dynamic;
    bool owned() const {return dynamic;}
    size_t size() const {return gfx::verts.size();}
    void reserve_extra(size_t n){assert(dynamic);gfx::verts.reserve(size()+n);}
    size_t capacity() const {return gfx::verts.capacity();}
    void commit_written(size_t n){assert(size()+n<=capacity());gfx::verts.resize(size()+n);}
    uint8_t* data(){return gfx::verts.data();}
 } verts;
} frame;
Frame& current_frame_packet(){return frame;}
''' + reserve + r'''
namespace detail { void increment_merged_draw_count(unsigned n){merged+=n;} }
}
''' + idx + 'abort();}\n' + append + r'''
int main(){
 std::mt19937 rng(139);
 g_gxState.lastVtxSize=8;g_gxState.vtxDesc[0]=GX_INDEX16;g_gxState.vtxDesc[1]=GX_NONE;
 for(unsigned t=0;t<5000;++t){
    const unsigned rows=1+rng()%16;
    const unsigned offset=rng()%65000;
    std::vector<u8> packet,vertices;
    std::vector<u16> indices;
    unsigned base=offset;
    for(unsigned i=0;i<rows;++i){
        const unsigned sizes[]={4,6,10,18};
        const unsigned n=sizes[rng()%4], prior=packet.size();
        packet.push_back(0x98);packet.push_back(0);packet.push_back(n);
        for(unsigned j=0;j<8*n;++j){packet.push_back(rng());vertices.push_back(packet.back());}
        for(unsigned j=2;j<n;++j){
           indices.push_back(base+j-2+(j&1));indices.push_back(base+j-1-(j&1));indices.push_back(base+j);
        }
        for(unsigned k=prior;k<packet.size();++k){
            auto r=rlnx::grid::scan(packet.data(),k);
            assert(r.rows==i && r.bytes==prior && r.vertices==base-offset);
        }
        base+=n;
    }
    unsigned len=packet.size();
    for(u8 op:{0x61,0x10,0x08,0x40,0x99,0x00}){
        packet.resize(len);packet.push_back(op);packet.push_back(0);packet.push_back(4);
        packet.resize(len+35);
        auto r=rlnx::grid::scan(packet.data(),packet.size());
        assert(r.rows==rows && r.bytes==len && r.vertices==base-offset);
    }
    draw={{40,80},{8,8},offset,40,1};
    gfx::frame.verts.dynamic=t%2;
    if(!gfx::frame.verts.dynamic)gfx::verts.reserve(16+vertices.size());
    gfx::indices.clear();gfx::verts.clear();gfx::merged=0;
    auto go=[&](){return append_grid(packet.data(),rows,base-offset);};
    g_gxState.dirty=1;assert(!go());g_gxState.dirty=0;
    g_gxState.zFreeze=1;assert(!go());g_gxState.zFreeze=0;
    draw.vtxCount=65535;assert(!go());draw.vtxCount=offset;
    room=false;assert(!go());room=true;reserve=false;assert(!go());reserve=true;
    assert(!gfx::merged && gfx::verts.empty() && gfx::indices.empty());
    gfx::verts.assign(16,0xfe);vertices.insert(vertices.begin(),16,0xfe);
    assert(go());
    assert(gfx::indices==indices && gfx::verts==vertices && gfx::merged==rows);
    assert(draw.vtxCount==base && draw.indexCount==40+indices.size());
    assert(!memcmp(last,vertices.data()+vertices.size()-24,24));
 }
 puts("5000 mixed strip runs passed, all byte splits, winding, vertex data, guards and final depth reference");
}
'''
with tempfile.TemporaryDirectory(dir='build-switch/tmp') as tmp:
    path = Path(tmp)/'grid.cpp'
    path.write_text(code)
    exe = path.with_suffix('.exe')
    subprocess.run(['g++','-I.','-std=c++20','-O2',path,'-o',exe],check=True)
    subprocess.run([exe],check=True)
