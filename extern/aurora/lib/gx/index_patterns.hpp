// RL-NX: Stage 29. CPU-cached canonical patterns; no mapped GPU writes or draw reordering.
#pragma once
#include <array>
#include <cstdint>
#include <cstring>
namespace aurora::gx::fifo::patterns {
constexpr unsigned limit=1024;
enum class Kind { Quads, Triangles, Fan, Strip };
constexpr unsigned count(Kind kind,unsigned n) {
  if(kind==Kind::Quads)return (n/4)*6+((n%4)==3?3:0);
  if(kind==Kind::Triangles)return n-n%3;
  return n<3?0:(n-2)*3;
}
constexpr auto make(Kind kind) {
  std::array<uint16_t,3*limit> a{};unsigned at=0;
  if(kind==Kind::Quads)for(unsigned v=0;v<limit;v+=4){a[at++]=v;a[at++]=v+1;a[at++]=v+2;a[at++]=v+2;a[at++]=v+3;a[at++]=v;}
  else if(kind==Kind::Triangles)for(unsigned v=0;v<limit;++v)a[at++]=v;
  else for(unsigned v=2;v<limit;++v){
    if(kind==Kind::Fan){a[at++]=0;a[at++]=v-1;}
    else if(v&1){a[at++]=v-1;a[at++]=v-2;}
    else {a[at++]=v-2;a[at++]=v-1;}
    a[at++]=v;
  }
  return a;
}
inline constexpr std::array tables={make(Kind::Quads),make(Kind::Triangles),make(Kind::Fan),make(Kind::Strip)};
// RL-NX: One reserve and commit per draw. Larger/unrecognized primitives retain the old path.
template<class Buffer> bool append(Buffer& buf,Kind kind,uint16_t base,uint16_t vertices,uint16_t& result) {
  if(vertices>limit)return false;
  const unsigned n=count(kind,vertices);const size_t bytes=size_t(n)*sizeof(uint16_t);
  if(n==0){result=0;return true;} // RL-NX: no null-buffer arithmetic for empty primitives.
  buf.reserve_extra(bytes);auto* out=buf.data()+buf.size();const auto* in=tables[unsigned(kind)].data();
  if(base==0)std::memcpy(out,in,bytes);
  else for(unsigned i=0;i<n;++i){const uint16_t index=uint16_t(base+in[i]);std::memcpy(out+2*i,&index,2);}
  buf.commit_written(bytes);result=uint16_t(n);return true;
}
} // namespace aurora::gx::fifo::patterns
