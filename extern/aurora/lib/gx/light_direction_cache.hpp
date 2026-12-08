// RL-NX: Stage 38 FIFO-thread-only direction cache; preserve every other byte of each live Light.
#pragma once
#include <array>
#include <cstddef>
#include <cstring>
#include <utility>
namespace aurora::gx::detail {
template <class Light, std::size_t Count> class LightDirectionCache {
  using Direction = decltype(std::declval<Light>().dir);
  struct Entry { Direction raw{}, normalized{}; bool valid=false; };
  std::array<Entry, Count> entries{};
public:
  template <class Normalize>
  Light get(const Light& light, std::size_t slot, bool enabled, Normalize normalize, bool& hit) {
    hit=false;
    if (!enabled || slot>=Count) return normalize(light);
    auto& entry=entries[slot];
    // RL-NX: Include w, signed zeros and NaN payloads; zero-length normalization preserves the original direction.
    if (!entry.valid || std::memcmp(&entry.raw,&light.dir,sizeof(Direction))!=0) {
      entry.raw=light.dir;
      entry.normalized=normalize(light).dir;
      entry.valid=true;
    } else hit=true;
    Light out=light;
    out.dir=entry.normalized;
    return out;
  }
};
} // RL-NX: aurora::gx::detail
