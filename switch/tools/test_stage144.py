"""Compile Stage 144 production key comparison and texture lookup against reference logic."""
from pathlib import Path
import subprocess
import tempfile

gx = Path("extern/aurora/lib/gx")
shader = (gx / "shader_info.cpp").read_text(encoding="utf8")
texture = (gx / "texture.cpp").read_text(encoding="utf8")


def extract(text, start, end):
    pos = text.index(start)
    return text[pos:text.index(end, pos)]


code = r"""
#include <array>
#include <cassert>
#include <cstdio>
#include <cstdint>
#include <cstring>
#include <memory>
#include <random>
using u8=uint8_t;
using u32=uint32_t;
using u64=uint64_t;
struct GXTexObj_ { u32 texObjId, texDataVersion, serial; };
namespace gfx { using TextureHandle=std::shared_ptr<unsigned>; }
struct Binding {
    GXTexObj_ texObj;
    unsigned* rawRef;
    u32 tlutObjId,tlutDataVersion;
    u64 generation;
};
int touches=0;
void touch_bound_texture(const GXTexObj_&) { ++touches; }
""" + extract(shader, "  struct UniformKey {", "  materialOffset = UINT32_MAX;") + extract(
    texture, "  struct TexMruEntry {", "  static constexpr size_t kTexMruSets"
) + r"""
int main() {
    std::mt19937 rng(144);
    for (int trial=0; trial<50000; ++trial) {
        UniformKey a{}, b{};
        a.scalarLen=(rng()%17)*4;
        for(auto& x:a.scalarWords) x=rng();
        for(auto& x:a.lightMasks) x=rng();
        for(auto& x:a.vp) x=rng();
        a.layoutBits=rng(); a.chanSrcMask=rng(); a.texScaleGen=rng();
        a.lightsGen=rng(); a.fogGen=rng(); a.scalarHash=rng();
        a.projGen=rng(); a.posMtxGen=rng(); a.texMtxGen=rng(); a.nrmMtxGen=rng();
        b.assignActive(a);
        assert(a==b && a.sameMaterial(b));
        int k=trial%15;
        switch(k){
          case 0: ++b.projGen;break;
          case 1: ++b.posMtxGen;break;
          case 2: ++b.texMtxGen;break;
          case 3: ++b.nrmMtxGen;break;
          case 4: ++b.scalarHash;break;
          case 5: ++b.layoutBits;break;
          case 6: ++b.texScaleGen;break;
          case 7: ++b.lightsGen;break;
          case 8: ++b.fogGen;break;
          case 9: ++b.chanSrcMask;break;
          case 10: ++b.lightMasks[rng()%4];break;
          case 11: ++b.vp[rng()%8];break;
          case 12: b.scalarLen^=4;break;
          case 13: if(b.scalarLen) ++b.scalarWords[rng()%b.scalarLen];break;
          case 14: if(b.scalarLen<64) ++b.scalarWords[b.scalarLen];break;
        }
        bool unchanged=k==14 || (k==13 && !b.scalarLen);
        assert((a==b)==unchanged);
        assert(a.sameMaterial(b)==(unchanged || k<5));
    }
    // Force conflicts in one set. Compare both ways to a fixed-order scan.
    TexMruSet set{};
    struct Ref {u32 id,ver,p,v,serial;u64 gen,touched;};
    Ref old[2]{};
    unsigned next=0, hits=0;
    u64 s_bindGeneration=UINT32_MAX-2ULL;
    for (unsigned i=1;i<=100000;++i){
        if(i%127==0) ++s_bindGeneration;
        u64 s_frameCount=i/9;
        GXTexObj_ loadedObj{1u+u32(rng()%3),u32(rng()%2),i};
        u32 palTlutId=rng()%2,palTlutVer=palTlutId ? rng()%2 : 0;
        int found=-1;
        for(int j=0;j<2;++j){
            auto& r=old[j];
            if(r.id==loadedObj.texObjId && r.ver==loadedObj.texDataVersion &&
               r.p==palTlutId && r.v==palTlutVer && r.gen==s_bindGeneration) found=j;
        }
        Binding textureBind{};
        touches=0;
""" + extract(texture, "      bool mruHit = false;", "      if (mruHit) continue;") + r"""
        assert(mruHit==(found>=0));
        if(mruHit) {
            ++hits;
            auto& r=old[found];
            assert(textureBind.texObj.serial==r.serial && *textureBind.rawRef==r.serial);
            assert(textureBind.generation==r.gen && textureBind.tlutObjId==r.p && textureBind.tlutDataVersion==r.v);
            assert(touches==(r.touched!=s_frameCount));
            r.touched=s_frameCount;
            next=found^1;
        } else {
            auto obj=loadedObj;
            auto handle=std::make_shared<unsigned>(i);
""" + extract(texture, "      const u8 victim = (set.way", "\n    }") + r"""
            old[next]={obj.texObjId,obj.texDataVersion,palTlutId,palTlutVer,i,s_bindGeneration,s_frameCount};
            next^=1;
        }
        assert(next==set.nextWay);
    }
    assert(hits>10000);
    printf("50000 uniform comparisons and 100000 texture probes passed (%u hits)\n",hits);
}
"""
with tempfile.TemporaryDirectory() as tmp:
    path = Path(tmp)
    (path / "test.cpp").write_text(code, encoding="utf8")
    subprocess.run(["g++", "-O2", "-std=c++20", "test.cpp", "-o", "test.exe"], cwd=path, check=True)
    subprocess.run([path.resolve() / "test.exe"], cwd=path, check=True)
