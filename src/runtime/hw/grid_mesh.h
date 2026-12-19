// Stage 138. Raw GX strips have no guest DL address. Keep them separate
// from the DL cache and require exact command bytes and format on every hit.
#pragma once
#include "../../../extern/aurora/lib/gx/compiled_mesh.hpp"

namespace rlnx::gxmesh {
class GridCache {
    struct Set { Mesh* ways[4]{}; unsigned next=0; };
    Set sets[256]{};
public:
    GridCache()=default;
    GridCache(const GridCache&)=delete;
    GridCache& operator=(const GridCache&)=delete;
    ~GridCache() {
        for(auto& set:sets) for(auto* m:set.ways) if(m) m->release();
    }
    Mesh* find(const uint8_t* p, size_t available, uint32_t lo, uint32_t hi,
               uint32_t a, uint32_t b, uint32_t c, bool& hit) {
        hit=false;
        if(available<3 || p[0]!=0x98 || p[1] || (lo&511) || ((lo>>9)&3)!=3) return nullptr;
        // No direct attributes, PNMTXIDX, or NBT. Exactly four 16-bit indices.
        if((lo>>11)&3) return nullptr;
        uint32_t desc=((lo>>13)&15) | ((hi&65535)<<4);
        unsigned refs=1;
        while(desc) {
            if(desc&3) {
                if((desc&3)!=3) return nullptr;
                ++refs;
            }
            desc>>=2;
        }
        if(refs!=4) return nullptr;
        const unsigned n=p[2], rows=n==18?8:n==10?4:n==6?2:0;
        const unsigned row=3+8*n, bytes=row*rows;
        if(!rows || bytes>available) return nullptr;
        for(unsigned i=1;i<rows;++i)
            if(std::memcmp(p,p+i*row,3)) return nullptr;
        const auto hash=mesh_probe(p,bytes);
        auto& set=sets[(hash^(hash>>32))&255];
        for(auto* m:set.ways) {
            if(!m || m->probe!=hash || m->original.size()!=bytes) continue;
            const auto& k=m->key.cp;
            if(k[0]==lo && k[1]==hi && k[2]==a && k[3]==b && k[4]==c &&
               std::memcmp(p,m->original.data(),bytes)==0) {
                hit=true;
                return m;
            }
        }
        if(counters[7].load(std::memory_order_relaxed)+8192>48u*1024u*1024u) return nullptr;
        Key key{};
        key.cp={lo,hi,a,b,c};
        std::vector<Draw> draws;
        draws.reserve(rows);
        const unsigned ix=(n-2)*3;
        for(unsigned i=0;i<rows;++i)
            draws.push_back({row*i,n,n*i,ix*i,ix,0x98});
        auto*& slot=set.ways[set.next++&3];
        if(slot) slot->release(); // queued frames keep their independent leases
        slot=new Mesh(key,8,0,rows*n,rows*ix,{p,bytes},std::move(draws));
        return slot;
    }
};
}
