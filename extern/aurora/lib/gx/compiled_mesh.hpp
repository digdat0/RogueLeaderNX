// RL-NX (Stage75): Reusable immutable geometry, compiled once outside the game thread.
#pragma once
#include "prepared_state.hpp"
#include <algorithm>
#include <array>
#include <atomic>
#include <cstdint>
#include <cstring>
#include <span>
#include <vector>
extern "C" void rlnxGxMeshesSet(int);
extern "C" int rlnxGxMeshesOn();
extern "C" void rlnxGxMeshesTotals(uint64_t*);
namespace rlnx::gxmesh {
// RL-NX: Metrics: cache hits,admissions,compiled meshes,original draws batched,native submissions,
// semantic fallbacks,rejected runs,live bytes. Each stage updates by mesh, never by vertex.
inline std::atomic<uint64_t> counters[9]{};
inline std::atomic<bool> enabled{false};
inline uint16_t be16(const uint8_t* p){return uint16_t(p[0])<<8|p[1];}
// RL-NX (Stage124): Fast 64-bit head+mid+tail probe replaces full-buffer memcmp on gxmesh::Cache hits.
inline uint64_t mesh_probe(const uint8_t* p, size_t n) noexcept {
 uint64_t a=0,b=0,c=0;
 if(n>=8){memcpy(&a,p,8);memcpy(&b,p+(n>>1)-4,8);memcpy(&c,p+n-8,8);}
 else{for(size_t i=0;i<n;++i)a=(a<<8)|p[i];}
 uint64_t h=a^0x9e3779b97f4a7c15ull; h^=b*0xbf58476d1ce4e5b9ull; h^=c*0x94d049bb133111ebull; h^=h>>31; return h;
}
struct Key {uint32_t address;std::array<uint32_t,26> cp;bool operator==(const Key&)const=default;};
struct Draw {uint32_t offset,vertices,vertexBase,indexBase,indexCount;uint8_t op;};
struct Mesh {
 std::atomic<uint32_t> refs{1}; // RL-NX: cache owns one reference; ring and preparation acquire independent leases.
 const Key key;const uint32_t stride,format,vertexCount,indexCount,charge;
 const uint64_t probe; // RL-NX (Stage124)
 // RL-NX (Stage148): unique per Mesh object, so a frame-local reuse key survives address reuse.
 inline static std::atomic<uint64_t> nextSerial{1};
 const uint64_t serial=nextSerial.fetch_add(1,std::memory_order_relaxed);
 const std::vector<uint8_t> original;const std::vector<Draw> draws;
 std::vector<uint8_t> vertices;std::vector<uint16_t> indices;
 gxprep::InputPlan input;std::array<uint32_t,12> maxIndex{};
 bool compiled=false; // RL-NX: bridge-owner only until immutable compiled data is published to preparation.
 Mesh(Key k,uint32_t s,uint32_t f,uint32_t v,uint32_t i,std::span<const uint8_t> raw,std::vector<Draw> d)
 :key(k),stride(s),format(f),vertexCount(v),indexCount(i),charge(uint32_t(sizeof(Mesh)+raw.size()+d.capacity()*sizeof(Draw)+uint64_t(v)*s+i*2)),probe(mesh_probe(raw.data(),raw.size())),original(raw.begin(),raw.end()),draws(std::move(d)){counters[7].fetch_add(charge,std::memory_order_relaxed);}
 ~Mesh(){counters[7].fetch_sub(charge,std::memory_order_relaxed);}
 Mesh(const Mesh&)=delete;
 void retain(){refs.fetch_add(1,std::memory_order_relaxed);}
 void release(){if(refs.fetch_sub(1,std::memory_order_acq_rel)==1)delete this;}
 // RL-NX: Independent draw ranges have disjoint output spans. May run on a native helper, never guest code.
 void compile_range(uint32_t begin,uint32_t end){
  for(uint32_t j=begin;j<end;++j){const auto& d=draws[j];
   memcpy(vertices.data()+size_t(d.vertexBase)*stride,original.data()+d.offset+3,size_t(d.vertices)*stride);
   uint32_t at=d.indexBase;auto emit=[&](uint32_t a,uint32_t b,uint32_t c){indices[at++]=uint16_t(d.vertexBase+a);indices[at++]=uint16_t(d.vertexBase+b);indices[at++]=uint16_t(d.vertexBase+c);};
   switch(d.op&0xf8){
    case 0x80:for(uint32_t v=0;v<d.vertices;v+=4){emit(v,v+1,v+2);emit(v+2,v+3,v);}break;
    case 0x90:for(uint32_t v=0;v<d.vertices;v+=3)emit(v,v+1,v+2);break;
    case 0x98:for(uint32_t v=2;v<d.vertices;++v)if(v&1)emit(v-1,v-2,v);else emit(v-2,v-1,v);break;
    case 0xa0:for(uint32_t v=2;v<d.vertices;++v)emit(0,v-1,v);break;
   }
  }
 }
 void finish_compile(){
  for(uint32_t r=0;r<input.count;++r){const auto& ref=input.refs[r];uint32_t maximum=0;
   for(uint32_t v=0;v<vertexCount;++v)for(uint32_t k=0;k<ref.count;++k){auto* p=vertices.data()+size_t(v)*stride+ref.offset+k*ref.bytes;maximum=std::max(maximum,ref.bytes==1?uint32_t(*p):uint32_t(be16(p)));}
   maxIndex[r]=maximum;
  }
  compiled=true;counters[2].fetch_add(1,std::memory_order_relaxed);
 }
};
// RL-NX: Producer-owned bounded cache. Exact byte comparison catches mutable lists and address reuse;
// outstanding leases keep prior versions alive until both bridge and preparation have finished.
class Cache {
 struct Slot{Mesh* mesh=nullptr;uint64_t used=0;};std::array<Slot,4096> slots{};uint64_t clock=0; // RL-NX (Stage104): 1024 four-way sets eliminate heavy-level conflict thrashing.
public:
 ~Cache(){clear();}
 void clear(){for(auto& slot:slots)if(slot.mesh){slot.mesh->release();slot.mesh=nullptr;}}
 Mesh* find_or_admit(Key key,std::span<const uint8_t> available,const std::array<uint32_t,8>& strides){
  if(available.empty()||available.size()>4u*1024u*1024u)return nullptr;
  // RL-NX: High product bits distribute aligned addresses; four ways retain recurring material-format variants.
  const uint32_t base=uint32_t((uint64_t(key.address)*0x9e3779b97f4a7c15ull)>>54)*4; // RL-NX (Stage104): 1024 sets x 4 ways.
  Slot* victim=&slots[base];
  for(uint32_t way=0;way<4;++way){auto& candidate=slots[base+way];auto* m=candidate.mesh;
   if(!m){victim=&candidate;continue;}
   const uint32_t vat=2+m->format*3;
   const bool sameInput=m->key.address==key.address&&m->key.cp[0]==key.cp[0]&&m->key.cp[1]==key.cp[1]&&
     m->key.cp[vat]==key.cp[vat]&&m->key.cp[vat+1]==key.cp[vat+1]&&m->key.cp[vat+2]==key.cp[vat+2];
   const bool sameBytes = available.size()>=m->original.size() &&
     (m->original.size()<=64 ? (memcmp(available.data(),m->original.data(),m->original.size())==0)
                             : (mesh_probe(available.data(),m->original.size())==m->probe));
   if(sameInput&&sameBytes){candidate.used=++clock;counters[0].fetch_add(1,std::memory_order_relaxed);return m;}
   if(victim->mesh&&candidate.used<victim->used)victim=&candidate;
  }
  auto& slot=*victim;
  uint32_t pos=0,vertices=0,indices=0,fmt=8,stride=0;std::vector<Draw> draws;
  while(pos<available.size()){
   const uint8_t op=available[pos];if(!op){++pos;continue;}
   const auto primitive=op&0xf8;
   if(primitive!=0x80&&primitive!=0x90&&primitive!=0x98&&primitive!=0xa0)break;
   if(available.size()-pos<3)break;
   const uint32_t f=op&7,n=be16(available.data()+pos+1),s=strides[f];
   const uint64_t bytes=3+uint64_t(n)*s;
   if(!s||bytes>available.size()-pos||n<3||(primitive==0x80&&n%4)||(primitive==0x90&&n%3))break;
   if(fmt==8){fmt=f;stride=s;}else if(f!=fmt)break;
   const uint32_t ix=primitive==0x80?n/4*6:primitive==0x90?n:(n-2)*3;
   if(vertices+n>65535||indices+ix>65535||draws.size()>=4096)break;
   draws.push_back({pos,n,vertices,indices,ix,op});vertices+=n;indices+=ix;pos+=uint32_t(bytes);
  }
  if(draws.empty()){counters[6].fetch_add(1,std::memory_order_relaxed);return nullptr;}
  const uint64_t charge=sizeof(Mesh)+pos+draws.capacity()*sizeof(Draw)+uint64_t(vertices)*stride+indices*2;
  constexpr uint64_t budget=48u*1024u*1024u; // RL-NX (Stage89): 48 MiB ceiling for larger heavy-level working sets.
  if(counters[7].load(std::memory_order_relaxed)+charge>budget){
   for(auto& s:slots)if(s.mesh&&s.mesh->refs.load(std::memory_order_acquire)==1){s.mesh->release();s.mesh=nullptr;}
   if(counters[7].load(std::memory_order_relaxed)+charge>budget)return nullptr;
  }
  if(slot.mesh)slot.mesh->release();
  slot.mesh=new Mesh(key,stride,fmt,vertices,indices,available.first(pos),std::move(draws));slot.used=++clock;
  counters[1].fetch_add(1,std::memory_order_relaxed);return slot.mesh;
 }
};
} // namespace rlnx::gxmesh
