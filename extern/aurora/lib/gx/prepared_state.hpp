// RL-NX: Stage69 immutable input plans and bounded exact-key resource preparation.
#pragma once
#include <cstddef>
#include <array>
#include <atomic>
#include <cstdint>
#include <utility>
extern "C" int rlnxGxPreparedOn();
namespace rlnx::gxprep {
struct InputPlan {
  struct Ref { uint32_t array,offset,bytes,count; } refs[12]{};
  uint32_t count=0,stride=0;
  std::array<uint32_t,5> registers{};
  uint32_t posOffset=0,posType=0,compType=0,components=0,componentSize=0,frac=0;
  int32_t matrixOffset=-1;
};
// RL-NX: One FIFO consumer owns plain counters; reporter snapshots lag at most255 notes.
inline uint64_t totals[6]{};
inline std::atomic<uint64_t> published[6]{};
inline void note(unsigned kind) {
  ++totals[kind];static uint32_t calls=0;
  if((++calls&255)==0)for(unsigned i=0;i<6;++i)published[i].store(totals[i],std::memory_order_relaxed);
}
template<class Key,class Value,std::size_t N> struct ExactCache {
  struct Entry { bool valid=false;Key key{};Value value{}; };
  std::array<Entry,N> entries{};
  Entry& slot(uint64_t hash) {return entries[hash%N];}
  Value* find(const Key& key,uint64_t hash) {auto& e=slot(hash);return e.valid&&e.key==key?&e.value:nullptr;}
  void put(const Key& key,uint64_t hash,Value value) {auto& e=slot(hash);e.valid=false;e.key=key;e.value=std::move(value);e.valid=true;}
  void clear() {for(auto& e:entries){e.valid=false;e.value={};}}
};
// RL-NX: This selects a slot only. Complete value equality, never a hash alone, permits reuse.
inline uint64_t mix(uint64_t h,uint64_t v) {return (h^(v+0x9e3779b97f4a7c15ull+(h<<6)+(h>>2)));}
} // namespace rlnx::gxprep
