"""Replay the production Stage 138 grid and UBO paths with a mock GPU arena."""
from pathlib import Path
import subprocess
import tempfile

def part(path, start, end):
    data = Path(path).read_text()
    i = data.index(start)
    return data[i:data.index(end, i)]

shader = 'extern/aurora/lib/gx/shader_info.cpp'
code = r"""
#include <cassert>
#include <cstdint>
#include <cstring>
#include <random>
#include <cstdio>
#include <vector>
using u8=uint8_t; using u32=uint32_t; using u64=uint64_t;
namespace s136 {
enum {Grid, Emit4, Emit6, Emit10, Emit18, DirectGrid, RangeHits, Avoided, Pack, Prefix, MatrixWritten, MaterialWritten};
bool pack=true;
bool on(int){return pack;}
void add(int,size_t=0){}
int hits=0;
void note138(int id,size_t=0){hits+=id==Prefix;}
}
struct Ctx {u32 r[5];};
std::vector<u8> bytes;
u8* gxPacketSpace(u8* scratch,unsigned){return scratch;}
void gxPacketFinish(u8* p,u8*,unsigned n){bytes.assign(p,p+n);}
struct uint32x4_t { u32 x[4]; };
u32 vdup_n_u32(u32 x){return x;}
uint32x4_t vdupq_n_u32(u32 x){return {x,x,x,x};}
uint32x4_t vcombine_u32(u32 x,u32 y){return {x,x,y,y};}
uint32x4_t vaddq_u32(uint32x4_t x,uint32x4_t y){
    for(int i=0;i<4;++i)x.x[i]+=y.x[i];
    return x;
}
uint32x4_t vreinterpretq_u8_u32(uint32x4_t x){return x;}
uint32x4_t vrev32q_u8(uint32x4_t x){for(auto& v:x.x)v=__builtin_bswap32(v);return x;}
void vst1q_u8(u8* p,uint32x4_t x){memcpy(p,&x,16);}
""" + part('src/runtime/hle_hot_culling.cpp','template<unsigned Rows, unsigned Pairs','\n#endif') + r"""
template<unsigned Rows,unsigned Pairs,bool Advance=true>
void checkGrid(u32 a,u32 b){
    Ctx c{};
    c.r[3]=a; c.r[4]=b;
    gridPacket138<Rows,Pairs,Advance>(c);
    a=(a<<16)|(a&65535); b=(b<<16)|(b&65535);
    unsigned i=0;
    for(unsigned y=0;y<Rows;++y){
        assert(bytes[i++]==0x98 && bytes[i++]==0 && bytes[i++]==Pairs*2);
        for(unsigned j=0;j<Pairs;++j)
            for(unsigned k=0;k<4;++k){
                u32 w=__builtin_bswap32(a+(k>=2?b:0)+j*65537);
                assert(!memcmp(&w,&bytes[i],4)); i+=4;
            }
        if(Advance)a+=b;
    }
    assert(c.r[3]==a && c.r[4]==b && bytes.size()==i);
}
constexpr size_t MaxUniformSize=4096;
struct UnifiedMtxBlock {u8 data[1488];};
""" + part(shader,'struct alignas(16) OwnerBlock','static const UnifiedMtxBlock& owner_matrices') + r"""
namespace gfx {
struct Range{u32 offset=0,size=0;};
u8 arena[1024*1024];
u32 cursor=0;
struct UniformWriter{void append(const void* p,size_t n){memcpy(arena+cursor,p,n);cursor+=n;}};
bool try_fill_uniform(size_t n,auto emit,const void* ctx,Range& r){
    r={cursor,u32(n)}; UniformWriter w;emit(w,ctx);return true;
}
}
struct UniformKey {u64 layoutBits,lightsGen;u32 scalarLen,scalarWords[1];};
void replay(u32 curFrame,unsigned mat,unsigned hdr,unsigned rev,bool fast138){
    constexpr size_t dynamic=1584,header=96;
    auto& matrices=ownerBlock.matrices;
    matrixRevision=rev;
    memset(&matrices,rev,sizeof(matrices));
    UniformKey ukey{mat%3,mat%4,0,{}};
    // Stage 146 selects either scratch or owner storage below.
    u32 materialOffset=UINT32_MAX;
    gfx::Range range{};
    bool filled=false;
""" + part(shader,'    struct SplitCache {','    static bool rejected = false;') + r"""
    const bool same=last.frame==curFrame && last.key.scalarWords[0]==mat;
    if(!same){
        last.frame=curFrame;last.key=ukey;last.key.scalarWords[0]=mat;
        last.donor=UINT32_MAX;last.range={};last.length=dynamic+16+(mat%3)*16;
        memset(ownerBlock.material,mat,last.length-dynamic);
    }
""" + part(shader,'      const bool compareHeader =','      gfx::UniformWriter hw(') + '      memset(head,hdr,header);\n' + part(shader,'      const bool hit = compareHeader','      // Validate against') + part(shader,'        if (hit) {\n          s136::add(s136::RangeHits);','\n      }\n    }\n  }\n#endif') + r"""
    assert(filled && range.offset+dynamic<=gfx::cursor);
    assert(!memcmp(gfx::arena+range.offset,&ownerBlock,dynamic));
    u32 donor=materialOffset==UINT32_MAX?range.offset:materialOffset;
    assert(donor+last.length<=gfx::cursor);
    assert(!memcmp(gfx::arena+donor+dynamic,ownerBlock.material,last.length-dynamic));
}
int main(){
    std::mt19937 r(138);
    unsigned rev=0;
    for(unsigned i=0;i<10000;++i){
        auto a=r(), b=r();
        checkGrid<8,9>(a,b);checkGrid<4,5>(a,b);
        checkGrid<2,3>(a,b);checkGrid<1,2,false>(a,b);
    }
    for(unsigned f=0;f<1000;++f){
        gfx::cursor=0;memset(gfx::arena,0xee,sizeof(gfx::arena));
        for(unsigned i=0;i<200;++i){
            if(r()%5==0)++rev;
            s136::pack=r()%10!=0;
            replay(f,r()%16,r()%3,rev,s136::pack && r()%10!=0);
        }
    }
    assert(s136::hits>1000);
    printf("40000 grid packets, 200000 simulated uniform draws, %d prefix hits passed.\n",s136::hits);
}
"""
with tempfile.TemporaryDirectory(dir='build-switch/tmp') as tmp:
    path=Path(tmp)/'replay.cpp'
    path.write_text(code)
    exe=path.with_suffix('.exe')
    subprocess.run(['g++','-O2','-std=c++20',path,'-o',exe],check=True)
    subprocess.run([exe],check=True)
