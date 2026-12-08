// RL-NX (Stage81): Concrete immutable batches -> shared component jobs -> ordered ready draws.
#pragma once
#include "native_material.hpp"
#include "native_scheduler.hpp"
#include "../gfx/recording.hpp"

namespace aurora::gx::scene {
class SceneCoordinator;
class ResolvedMaterial {
  friend class SceneCoordinator;
  ResourceIdentity identity;
  std::unique_ptr<const SceneMaterialPlan> plan;
  gfx::RenderTargetLayout target;
  gfx::CompiledPipeline pipeline;
  wgpu::BindGroup textures;
  std::shared_ptr<const void> charge;
  bool uber=false;
public:
  ResolvedMaterial()=default;
};
enum class MaterialStatus { Ready, Pending, Invalid, Pressure };
struct MaterialResult {MaterialStatus status;std::shared_ptr<const ResolvedMaterial> version;};
struct SceneInput {
  std::shared_ptr<const GeometryVersion> geometry;
  std::shared_ptr<const ResolvedMaterial> material;
  std::array<ComponentLease,5> components;
  DrawImmediateData immediate{};
  gfx::Range indices{};
  u32 vertices=0,indexCount=0,instances=1;
};
struct SceneBatch {uint64_t frame=0;std::vector<SceneInput> draws;};
enum class BatchStatus { Accepted, Pressure, Invalid, Failed };
// RL-NX: All bounds are explicit. Native front ends must choose measured batch/grain sizes.
struct CoordinatorLimits {size_t jobs,draws,cacheEntries;uint64_t jobBytes,metadataBytes;u32 grain;};
struct CoordinatorStats {uint64_t batches=0,draws=0,writes=0,reused=0,fogUploads=0,synchronous=0;};
class SceneCoordinator {
  struct Slice;
  struct FogSlice;
  struct Task;
  friend struct Task;
  const std::thread::id m_owner=std::this_thread::get_id();
  const uint64_t m_deviceEpoch;
  const CoordinatorLimits m_limits;
  ResourceBudget m_metadata;
  NativeScheduler m_scheduler;
  // RL-NX (Stage91): O(1) hash-indexed circular ring replaces O(N) scan + erase(begin()).
  struct SliceHashEntry {
    const void* compPtr = nullptr;
    const ComponentProgram* progPtr = nullptr;
    size_t cacheIdx = 0;
    uint32_t generation = 0;
  };
  static constexpr size_t kSliceHashMask = 2047;
  std::vector<std::shared_ptr<Slice>> m_cache;
  size_t m_cacheCursor = 0;
  std::array<SliceHashEntry, 2048> m_sliceHash{};
  uint32_t m_sliceHashGen = 1;
  std::vector<std::shared_ptr<FogSlice>> m_fog;
  SceneTicket m_last{};
  uint64_t m_frame=0;
  bool m_failed=false,m_publishing=false;
  CoordinatorStats m_stats;
  void require_owner()const noexcept;
public:
  SceneCoordinator(uint64_t deviceEpoch,CoordinatorLimits limits);
  ~SceneCoordinator();
  SceneCoordinator(const SceneCoordinator&)=delete;
  SceneCoordinator&operator=(const SceneCoordinator&)=delete;
  // RL-NX: Ownership transfer prevents later material mutation. Pending never drops a draw.
  MaterialResult resolve_material(ResourceIdentity identity,std::unique_ptr<SceneMaterialPlan>& plan,const wgpu::BindGroup& textures,bool blocking=false);
  // RL-NX: Pressure/invalid preserves input and has no frame reservation/publication side effect.
  BatchStatus submit(std::unique_ptr<SceneBatch>& batch);
  bool barrier()noexcept;
  bool trim_cache()noexcept; // RL-NX: Drain/free reusable metadata, retry pressure in the same epoch.
  void frame_end()noexcept;
  void shutdown()noexcept; // RL-NX: Close/cancel/detach before device and mapped storage teardown.
  bool failed()const noexcept{return m_failed;}
  CoordinatorStats stats()const {require_owner();return m_stats;}
  SchedulerStats scheduler_stats()const{return m_scheduler.stats();}
};
// RL-NX: Owner-thread recorder hooks; no coordinator means a cold no-op on the GX path.
void native_scene_barrier()noexcept;
void native_scene_frame_end()noexcept;
void native_scene_shutdown()noexcept;
} // namespace aurora::gx::scene
