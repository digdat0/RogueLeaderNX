// From repo root: g++ -std=c++20 -O2 switch/tools/test_stage138.cpp -o build-switch/tmp/stage138/grid.exe
#include "../../src/runtime/hw/grid_mesh.h"
#include <cassert>
#include <cstdio>
#include <random>

using namespace rlnx::gxmesh;
int main() {
    std::mt19937 rng(138);
    unsigned cases=0;
    {
        GridCache cache;
        for (unsigned rows : {2,4,8}) for (unsigned trial=0;trial<1000;++trial) {
            const unsigned n=rows*2+2, row=3+8*n;
            std::vector<uint8_t> packet;
            uint32_t start=(rng()&65535)*65537u;
            const uint32_t step=(rng()&65535)*65537u;
            for(unsigned y=0;y<rows;++y) {
                packet.insert(packet.end(),{0x98,0,uint8_t(n)});
                for(unsigned i=0;i<n;++i) {
                    const uint32_t x=start+(i>>1)*65537u+(i&1)*step;
                    for(int j=0;j<2;++j) for(int s=24;s>=0;s-=8)
                        packet.push_back(uint8_t(x>>s));
                }
                start+=step;
            }
            bool hit=false;
            auto find=[&](size_t length,uint32_t lo=3<<9,uint32_t hi=63) {
                return cache.find(packet.data(),length,lo,hi,1,2,3,hit);
            };
            for(size_t end=0;end<packet.size();++end) assert(!find(end));
            assert(!find(packet.size(),1<<9));
            assert(!find(packet.size(),3<<9,3));
            assert(!find(packet.size(),3<<9|1));
            packet[row]=0x61;
            assert(!find(packet.size()));
            packet[row]=0x98;
            auto* m=find(packet.size());
            assert(m && !hit);
            m->retain();
            assert(m->vertexCount==rows*n && m->indexCount==rows*(n-2)*3);
            m->vertices.resize(8*m->vertexCount);
            m->indices.resize(m->indexCount);
            m->compile_range(0,rows);
            size_t k=0;
            for(unsigned y=0;y<rows;++y) {
                assert(!memcmp(packet.data()+row*y+3,m->vertices.data()+8*n*y,8*n));
                for(unsigned j=2;j<n;++j) {
                    const unsigned v=y*n+j;
                    assert(m->indices[k++]==v-2+(j&1));
                    assert(m->indices[k++]==v-1-(j&1));
                    assert(m->indices[k++]==v);
                }
            }
            assert(find(packet.size())==m && hit);
            packet[13]^=1; // outside the three probe words
            assert(find(packet.size())!=m && !hit);
            assert(m->original[13]!=packet[13]);
            m->release();
            ++cases;
        }
    }
    assert(!counters[7].load());
    std::printf("%u mesh packets passed, including all truncated prefixes, indices and cache mutations.\n",cases);
}
