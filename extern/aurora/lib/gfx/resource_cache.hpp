#pragma once

#include "types.hpp"

namespace aurora::gfx {

BindGroupRef bind_group_ref(const WGPUBindGroupDescriptor& descriptor);
bool touch_bind_group(BindGroupRef id); // RL-NX: Stage69 validate/touch a prepared resource lease.
uint32_t bind_group_cache_epoch() noexcept; // RL-NX (Stage106): Monotonic epoch bumped on clear_bind_group_cache().
wgpu::BindGroup find_bind_group(BindGroupRef id);
// RL-NX (Stage124): Zero-refcount raw pointer lookup into render-worker TLS cache.
WGPUBindGroup find_bind_group_raw(BindGroupRef id);
wgpu::Sampler sampler_ref(const wgpu::SamplerDescriptor& descriptor);

namespace detail {
void clear_bind_group_cache();
void expire_cached_bind_groups();
void shutdown_resource_cache();
} // namespace detail

} // namespace aurora::gfx
