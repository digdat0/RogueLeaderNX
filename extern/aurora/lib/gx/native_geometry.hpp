// RL-NX (Stage79): Immutable persistent buffers are bound directly by native ready draws.
#pragma once
#include "native_resource_budget.hpp"
#include "../gfx/types.hpp"
#include <span>
#include <thread>

namespace aurora::gx::scene {
// RL-NX: Owned decoded source, never guest/VM pointers. The compile call consumes unique ownership.
struct GeometrySource {
  ResourceIdentity identity;
  std::vector<uint8_t> vertices, arrays, indices;
};
class GeometryStore;
class GeometryVersion {
  friend class GeometryStore;
  std::shared_ptr<const void> m_cpuCharge,m_gpuCharge;
  std::unique_ptr<const GeometrySource> m_source;
  wgpu::Buffer m_vertices,m_arrays,m_indices;
  wgpu::BindGroup m_storage;
public:
  const GeometrySource& source()const noexcept{return *m_source;}
  const wgpu::Buffer& index_buffer()const noexcept{return m_indices;}
  const wgpu::BindGroup& storage_group()const noexcept{return m_storage;}
};
enum class GeometryStatus { Ready, InvalidSource, IdentityConflict, Pressure };
struct GeometryResult { GeometryStatus status; std::shared_ptr<const GeometryVersion> version; };
// RL-NX: The coordinator supplies measured bounds/epoch. No global address-key cache or implicit
// mutation detection. Adapters must publish a new generation for a changed owned source.
class GeometryStore {
  struct Entry { ResourceIdentity identity;std::weak_ptr<const GeometryVersion> version; };
  ResourceBudget m_budget;
  uint64_t m_epoch;
  std::thread::id m_owner=std::this_thread::get_id();
  std::vector<Entry> m_entries;
public:
  GeometryStore(uint64_t deviceEpoch,uint64_t byteBudget,size_t maxVersions):m_budget(byteBudget),m_epoch(deviceEpoch),m_entries(maxVersions){}
  GeometryResult compile(std::unique_ptr<GeometrySource> source);
  uint64_t charged_bytes()const noexcept{return m_budget.used();}
};
} // namespace aurora::gx::scene
