#include "resource_cache.hpp"

#include "frame.hpp"
#include "hash.hpp"
#include "../webgpu/gpu.hpp"

#include <atomic> // RL-NX (Stage106)
#include <cstddef>
#include <cstdint>
#include <memory> // RL-NX (Stage120)
#include <mutex>
#include <vector> // RL-NX (Stage128)

#include <absl/container/flat_hash_map.h>
#include <tracy/Tracy.hpp>

namespace aurora {
// These specializations are coupled to Dawn's descriptor layouts. Hash only
// the value-bearing fields and referenced entries, skipping chains and labels.
template <>
inline HashType xxh3_hash(const WGPUBindGroupDescriptor& input, HashType seed) {
  constexpr auto offset = offsetof(WGPUBindGroupDescriptor, layout);
  const auto hash = xxh3_hash_s(reinterpret_cast<const u8*>(&input) + offset,
                                sizeof(WGPUBindGroupDescriptor) - offset - sizeof(void*), seed);
  return xxh3_hash_s(input.entries, sizeof(WGPUBindGroupEntry) * input.entryCount, hash);
}

template <>
inline HashType xxh3_hash(const wgpu::SamplerDescriptor& input, HashType seed) {
  constexpr auto offset = offsetof(wgpu::SamplerDescriptor, addressModeU);
  return xxh3_hash_s(reinterpret_cast<const u8*>(&input) + offset, sizeof(wgpu::SamplerDescriptor) - offset - 2, seed);
}
} // namespace aurora

namespace aurora::gfx {
namespace {

constexpr Module Log{"aurora::gfx"};

struct CachedBindGroup {
  wgpu::BindGroup bindGroup;
  uint32_t lastUsedFrame = 0;
};

// RL-NX (Stage128): Retain bind groups 240 frames & sweep every 120 frames (7.5x fewer TLS epoch wipes).
constexpr uint32_t BindGroupCacheRetainFrames = 240;
constexpr uint32_t BindGroupCacheSweepPeriod = 120;

absl::flat_hash_map<BindGroupRef, CachedBindGroup> g_cachedBindGroups;
absl::flat_hash_map<SamplerRef, wgpu::Sampler> g_cachedSamplers;
std::mutex g_bindGroupCacheMutex;
std::mutex g_samplerCacheMutex;
std::atomic<uint32_t> g_bindGroupCacheEpoch{1}; // RL-NX (Stage106)

} // namespace

namespace detail {

void clear_bind_group_cache() {
  std::lock_guard lock{g_bindGroupCacheMutex};
  g_cachedBindGroups.clear();
  g_bindGroupCacheEpoch.fetch_add(1, std::memory_order_release); // RL-NX (Stage106)
}

void expire_cached_bind_groups() {
  const auto frameIndex = current_frame();
  if (frameIndex == UINT32_MAX || frameIndex % BindGroupCacheSweepPeriod != 0) {
    return;
  }
  ZoneScoped;
  // RL-NX (Stage128): Destroy expired BindGroups outside g_bindGroupCacheMutex so Core 0/Core 2 never stall on nested kd::mutex.
  std::vector<wgpu::BindGroup> expired;
  {
    std::lock_guard lock{g_bindGroupCacheMutex};
    if (g_cachedBindGroups.empty()) {
      return;
    }
    for (auto it = g_cachedBindGroups.begin(); it != g_cachedBindGroups.end();) {
      if (frameIndex - it->second.lastUsedFrame > BindGroupCacheRetainFrames) {
        expired.push_back(std::move(it->second.bindGroup));
        g_cachedBindGroups.erase(it++);
      } else {
        ++it;
      }
    }
    if (!expired.empty()) {
      g_bindGroupCacheEpoch.fetch_add(1, std::memory_order_release); // RL-NX (Stage120)
    }
  }
}

void shutdown_resource_cache() {
  clear_bind_group_cache();
  std::lock_guard lock{g_samplerCacheMutex};
  g_cachedSamplers.clear();
  g_bindGroupCacheEpoch.fetch_add(1, std::memory_order_release); // RL-NX (Stage122): invalidate TLS sampler cache too.
}

} // namespace detail

// RL-NX (Stage126): Lock-free lazy TLS cache in bind_group_ref eliminates g_bindGroupCacheMutex contention with Core 2.
BindGroupRef bind_group_ref(const WGPUBindGroupDescriptor& descriptor) {
  const auto id = xxh3_hash(descriptor);
  const uint32_t curFrame = current_frame();
  const uint32_t ep = g_bindGroupCacheEpoch.load(std::memory_order_acquire);
  struct RefSlot {
    BindGroupRef id = 0;
    uint32_t epoch = 0;
    uint32_t frame = 0;
  };
  constexpr size_t kRefCacheSize = 4096; // RL-NX (Stage128): 4096 slots cut Hoth direct-mapped collisions.
  thread_local std::unique_ptr<RefSlot[]> tlsRefCache;
  if (!tlsRefCache) [[unlikely]] {
    tlsRefCache = std::make_unique<RefSlot[]>(kRefCacheSize);
  }
  const size_t idx = (id ^ (id >> 13) ^ (id >> 27)) & (kRefCacheSize - 1);
  RefSlot& slot = tlsRefCache[idx];
  // RL-NX (Stage127/128): BindGroupCacheRetainFrames is 240; refresh lastUsedFrame every 60 frames (~98% fewer locks).
  if (slot.id == id && slot.epoch == ep && slot.frame != 0 && (curFrame - slot.frame) < 60u) [[likely]] {
    return id;
  }
  bool needCreate = false;
  {
    std::lock_guard lock{g_bindGroupCacheMutex};
    const auto it = g_cachedBindGroups.find(id);
    if (it != g_cachedBindGroups.end()) [[likely]] {
      it->second.lastUsedFrame = curFrame;
    } else {
      needCreate = true;
    }
  }
  if (needCreate) [[unlikely]] {
    // Create bind group outside g_bindGroupCacheMutex so Core 2 never stalls waiting on kd::mutex.
    auto bindGroup = wgpu::BindGroup::Acquire(wgpuDeviceCreateBindGroup(webgpu::g_device.Get(), &descriptor));
    std::lock_guard lock{g_bindGroupCacheMutex};
    const auto [it, inserted] = g_cachedBindGroups.emplace(id, CachedBindGroup{
                                                                   .bindGroup = std::move(bindGroup),
                                                                   .lastUsedFrame = curFrame,
                                                               });
    if (!inserted) {
      it->second.lastUsedFrame = curFrame;
    }
  }
  slot = RefSlot{id, ep, curFrame};
  return id;
}

// RL-NX: Stage69 exact prepared-key hits still honor cache clear/expiry and frame retention.
bool touch_bind_group(BindGroupRef id) {
  std::lock_guard lock{g_bindGroupCacheMutex};
  auto it=g_cachedBindGroups.find(id);if(it==g_cachedBindGroups.end())return false;
  it->second.lastUsedFrame=current_frame();return true;
}
// RL-NX (Stage106): Lets FIFO thread skip per-draw mutex lock once touched this frame.
uint32_t bind_group_cache_epoch() noexcept {
  return g_bindGroupCacheEpoch.load(std::memory_order_acquire);
}
// RL-NX (Stage120/124): Lock-free lazy TLS cache returns raw WGPUBindGroup (zero AddRef/Release per draw on render worker).
WGPUBindGroup find_bind_group_raw(BindGroupRef id) {
  struct Slot {
    BindGroupRef id = 0;
    wgpu::BindGroup bg;
    uint32_t epoch = 0;
  };
  constexpr size_t kCacheSize = 4096; // RL-NX (Stage126/128): 4096 slots prevent Hoth direct-mapped thrashing.
  thread_local std::unique_ptr<Slot[]> tlsCache;
  thread_local uint32_t tlsEpoch = 0;
  const uint32_t ep = g_bindGroupCacheEpoch.load(std::memory_order_acquire);
  if (!tlsCache) [[unlikely]] {
    tlsCache = std::make_unique<Slot[]>(kCacheSize);
    tlsEpoch = ep;
  } else if (tlsEpoch != ep) [[unlikely]] {
    for (size_t i = 0; i < kCacheSize; ++i) {
      tlsCache[i] = Slot{};
    }
    tlsEpoch = ep;
  }
  const size_t idx = (id ^ (id >> 13) ^ (id >> 27)) & (kCacheSize - 1);
  Slot& slot = tlsCache[idx];
  if (slot.id == id && slot.epoch == ep && slot.bg) [[likely]] {
    return slot.bg.Get();
  }
  wgpu::BindGroup bg;
  uint32_t epNow = 0;
  {
    std::lock_guard lock{g_bindGroupCacheMutex};
    const auto it = g_cachedBindGroups.find(id);
    CHECK(it != g_cachedBindGroups.end(), "get_bind_group: failed to locate {:x}", id);
    bg = it->second.bindGroup;
    epNow = g_bindGroupCacheEpoch.load(std::memory_order_relaxed);
  }
  if (epNow == tlsEpoch) {
    slot.id = id;
    slot.bg = std::move(bg);
    slot.epoch = epNow;
    return slot.bg.Get();
  }
  thread_local wgpu::BindGroup tlsFallback;
  tlsFallback = std::move(bg);
  return tlsFallback.Get();
}

wgpu::BindGroup find_bind_group(BindGroupRef id) {
  WGPUBindGroup raw = find_bind_group_raw(id);
  wgpu::BindGroup bg = raw; // invokes AddRef via copy/assign
  return bg;
}

// RL-NX (Stage122): Lock-free lazy TLS cache in sampler_ref eliminates g_samplerCacheMutex stalls on Core 0.
wgpu::Sampler sampler_ref(const wgpu::SamplerDescriptor& descriptor) {
  const auto id = xxh3_hash(descriptor);
  struct Slot {
    HashType id = 0;
    wgpu::Sampler sampler;
    uint32_t epoch = 0;
  };
  constexpr size_t kCacheSize = 64;
  thread_local std::unique_ptr<Slot[]> tlsCache;
  thread_local uint32_t tlsEpoch = 0;
  const uint32_t ep = g_bindGroupCacheEpoch.load(std::memory_order_acquire);
  if (!tlsCache) [[unlikely]] {
    tlsCache = std::make_unique<Slot[]>(kCacheSize);
    tlsEpoch = ep;
  } else if (tlsEpoch != ep) [[unlikely]] {
    for (size_t i = 0; i < kCacheSize; ++i) {
      tlsCache[i] = Slot{};
    }
    tlsEpoch = ep;
  }
  const size_t idx = (id ^ (id >> 13) ^ (id >> 27)) & (kCacheSize - 1);
  Slot& slot = tlsCache[idx];
  if (slot.id == id && slot.epoch == ep && slot.sampler) [[likely]] {
    return slot.sampler;
  }
  wgpu::Sampler sampler;
  uint32_t epNow = 0;
  {
    std::lock_guard lock{g_samplerCacheMutex};
    auto it = g_cachedSamplers.find(id);
    if (it == g_cachedSamplers.end()) {
      it = g_cachedSamplers.try_emplace(id, webgpu::g_device.CreateSampler(&descriptor)).first;
    }
    sampler = it->second;
    epNow = g_bindGroupCacheEpoch.load(std::memory_order_relaxed);
  }
  if (epNow == tlsEpoch) {
    slot.id = id;
    slot.sampler = sampler;
    slot.epoch = epNow;
  }
  return sampler;
}

} // namespace aurora::gfx
