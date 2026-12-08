// RL-NX (Stage79): Owner-only creation; workers/frames retain immutable versions, not guest storage.
#include "native_geometry.hpp"
#include "../gfx/resources.hpp"
#include "../webgpu/gpu.hpp"
#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <limits>
#ifdef AURORA_GFX_DEKO3D
#include "direct.h"
#endif

namespace aurora::gx::scene {
GeometryResult GeometryStore::compile(std::unique_ptr<GeometrySource> source) {
  if(std::this_thread::get_id()!=m_owner)std::abort();
  if(!source||!source->identity.asset||!source->identity.generation||source->identity.deviceEpoch!=m_epoch||source->vertices.empty()||(source->indices.size()&1))return {GeometryStatus::InvalidSource,{}};
  Entry* slot=nullptr;
  for(auto& entry:m_entries) {
    auto existing=entry.version.lock();
    if(existing&&entry.identity==source->identity) {
      const auto& old=existing->source();
      if(old.vertices!=source->vertices||old.arrays!=source->arrays||old.indices!=source->indices)return {GeometryStatus::IdentityConflict,{}};
      return {GeometryStatus::Ready,std::move(existing)};
    }
    if(!existing&&!slot)slot=&entry;
  }
  if(!slot)return {GeometryStatus::Pressure,{}};
  std::array<const std::vector<uint8_t>*,3> inputs{&source->vertices,&source->arrays,&source->indices};
  std::array<uint32_t,3> lengths{};uint64_t cpuBytes=sizeof(GeometryVersion)+sizeof(GeometrySource),gpuBytes=0;
  for(size_t i=0;i<3;++i) {
    if(inputs[i]->size()>std::numeric_limits<uint32_t>::max()-4096u)return {GeometryStatus::InvalidSource,{}};
    lengths[i]=std::max(4u,(uint32_t(inputs[i]->size())+3u)&~3u);
    cpuBytes+=inputs[i]->capacity();
    // RL-NX: Native block_create rounds each buffer up to 4096, including tiny empty buffers.
    gpuBytes+=(uint64_t(lengths[i])+4095u)&~uint64_t(4095u);
  }
  auto cpuCharge=m_budget.acquire(cpuBytes);if(!cpuCharge)return {GeometryStatus::Pressure,{}};
  auto gpuCharge=m_budget.acquire(gpuBytes);if(!gpuCharge)return {GeometryStatus::Pressure,{}};
  auto version=std::make_shared<GeometryVersion>();
  version->m_cpuCharge=std::move(cpuCharge);version->m_gpuCharge=gpuCharge;
  std::array<wgpu::Buffer*,3> buffers{&version->m_vertices,&version->m_arrays,&version->m_indices};
  for(size_t i=0;i<3;++i) {
    const wgpu::BufferDescriptor desc{.label="Native immutable geometry", .usage=i==2?wgpu::BufferUsage::Index:wgpu::BufferUsage::Storage,
                                      .size=lengths[i], .mappedAtCreation=true};
    *buffers[i]=webgpu::g_device.CreateBuffer(&desc);
#ifdef AURORA_GFX_DEKO3D
    // RL-NX: Shared charge follows native blocks through recorded commands and fence-delayed frees.
    kd::direct::retain_buffer_lifetime(buffers[i]->Get(),gpuCharge);
#endif
    auto* target=static_cast<uint8_t*>(buffers[i]->GetMappedRange());
    std::memset(target,0,lengths[i]);if(!inputs[i]->empty())std::memcpy(target,inputs[i]->data(),inputs[i]->size());
    buffers[i]->Unmap();
  }
  const std::array<wgpu::BindGroupEntry,3> entries{{{.binding=0,.buffer=version->m_vertices,.size=lengths[0]},
                                                {.binding=1,.buffer=version->m_arrays,.size=lengths[1]},
                                                {.binding=2,.buffer=gfx::detail::resources().storageBuffer}}};
  const wgpu::BindGroupDescriptor group{.label="Native immutable geometry",.layout=gfx::detail::resources().sceneGeometryLayout,
                                       .entryCount=entries.size(),.entries=entries.data()};
  version->m_storage=webgpu::g_device.CreateBindGroup(&group);
  version->m_source=std::move(source);
  slot->identity=version->source().identity;slot->version=version;
  return {GeometryStatus::Ready,std::move(version)};
}
} // namespace aurora::gx::scene
