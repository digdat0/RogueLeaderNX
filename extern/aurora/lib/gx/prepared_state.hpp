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
// RL-NX (Stage107): 4-way set-associative ExactCache with u64 hash pre-check eliminates Hoth sampler/bind-group thrashing.
template<class Key,class Value,std::size_t N> struct ExactCache {
  static_assert((N & (N - 1)) == 0 && N >= 4, "ExactCache size must be power of two >= 4");
  static constexpr std::size_t kWays = 4;
  static constexpr std::size_t kSets = N / kWays;
  static constexpr std::size_t kSetMask = kSets - 1;
  struct Entry { uint64_t hash=0; bool valid=false; Key key{}; Value value{}; };
  std::array<Entry,N> entries{};
  std::array<uint8_t,kSets> nextVictim{};
  Value* find(const Key& key,uint64_t hash) {
    const std::size_t base = (hash & kSetMask) * kWays;
    for (std::size_t w = 0; w < kWays; ++w) {
      auto& e = entries[base + w];
      if (e.valid && e.hash == hash && e.key == key) return &e.value;
    }
    return nullptr;
  }
  void put(const Key& key,uint64_t hash,Value value) {
    const std::size_t set = hash & kSetMask;
    const std::size_t base = set * kWays;
    for (std::size_t w = 0; w < kWays; ++w) {
      auto& e = entries[base + w];
      if (!e.valid || (e.hash == hash && e.key == key)) {
        e.valid = false; e.hash = hash; e.key = key; e.value = std::move(value); e.valid = true;
        return;
      }
    }
    const std::size_t v = nextVictim[set]++ & (kWays - 1);
    auto& e = entries[base + v];
    e.valid = false; e.hash = hash; e.key = key; e.value = std::move(value); e.valid = true;
  }
  void clear() { for (auto& e : entries) { e.valid = false; e.value = {}; } nextVictim.fill(0); }
};
// RL-NX: This selects a slot only. Complete value equality, never a hash alone, permits reuse.
inline uint64_t mix(uint64_t h,uint64_t v) {return (h^(v+0x9e3779b97f4a7c15ull+(h<<6)+(h>>2)));}
} // namespace rlnx::gxprep
