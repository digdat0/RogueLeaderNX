// RL-NX (Stage87/88): Live Core 0 native scene runtime owning SceneCoordinator, persistent
// GeometryStore (direct + indexed-array meshes), cached material/component versions,
// and coarse native pass execution.
#pragma once
#include "native_coordinator.hpp"
#include "native_geometry.hpp"
#include "compiled_mesh.hpp"
#include <array>
#include <cstdint>
#include <memory>
#include <vector>

extern "C" void rlnxNativeSceneSet(int on);
extern "C" int rlnxNativeSceneOn();
extern "C" int rlnxNativeSceneActive();
extern "C" void rlnxNativeSceneBoot();
// RL-NX (Stage87/90): Totals: [0]=batches, [1]=draws, [2]=geomHits, [3]=geomCompiles,
// [4]=matHits, [5]=matCompiles, [6]=sliceReused, [7]=sliceWrites, [8]=fallbacks, [9]=passes,
// [10]=immDraws, [11]=immMerges.
extern "C" void rlnxNativeSceneTotals(uint64_t* out);

namespace aurora::gx::scene {

// RL-NX (Stage87): Owned immutable draw entry inside a coarse native pass submitted from Core 1.
// No guest pointers, no Ctx, no mutable GXState references.
struct NativePassDraw {
  ResourceIdentity geometryId{};
  std::vector<uint8_t> vertices;
  std::vector<uint8_t> indices;
  u32 vertexCount = 0;
  u32 indexCount = 0;
  GXPrimitive primitive = GX_TRIANGLES;
  GXVtxFmt vtxFmt = GX_VTXFMT0;
  GXState materialState{};
  bool inheritViewFromGx = true;
};

struct NativePassPayload {
  uint64_t passId = 0;
  uint32_t family = 0; // 1 = Hoth terrain, 2 = conventional terrain, 3 = models
  std::vector<NativePassDraw> draws;
};

class NativeSceneRuntime {
public:
  static NativeSceneRuntime* get() noexcept;
  static NativeSceneRuntime* ensure_active() noexcept;
  static void flush_pending() noexcept;
  static void on_barrier() noexcept;
  static void on_frame_end() noexcept;
  static void on_shutdown() noexcept;

  // Core 0 compiled-mesh native path (direct + indexed-array persistent GPU geometry).
  bool try_submit_compiled_mesh(const rlnx::gxmesh::Mesh& mesh, GXState& state) noexcept;

  // RL-NX (Stage90): Core 0 transient immediate-draw native path (frame-ring geometry,
  // O(1) MRU material cache, zero-copy 5-block component dedup, parallel constant writes).
  bool try_submit_immediate_draw(GXPrimitive prim, GXVtxFmt fmt, u16 vtxCount,
                                 gfx::Range vertRange, gfx::Range idxRange,
                                 u32 numIndices, u32 instanceCount,
                                 const DrawImmediateData& immediates, GXState& state) noexcept;
  SceneInput* pending_immediate_tail(u16 addVtxCount, gfx::Range& outVertRange) noexcept;
  void commit_immediate_merge(u32 addVertBytes, gfx::Range newIdxRange,
                              u32 addVtxCount, u32 addIndexCount) noexcept;

  // Core 0 coarse native pass execution (zero per-draw GX serialization).
  bool execute_scene_pass(const NativePassPayload& payload, const GXState& baseViewState) noexcept;

  void flush_batch() noexcept;
  void barrier() noexcept;
  void frame_end() noexcept;
  void shutdown() noexcept;

private:
  explicit NativeSceneRuntime(uint64_t epoch);
  ~NativeSceneRuntime();

  struct GeomCacheEntry {
    const void* meshPtr = nullptr;
    rlnx::gxmesh::Key key{};
    u32 vertexCount = 0;
    u32 indexCount = 0;
    u32 arrayBytes = 0;
    uint64_t arrayHashLo = 0; // RL-NX (Stage118): 128-bit XXH3 fingerprint removes redundant 2nd-pass memcmp.
    uint64_t arrayHashHi = 0;
    std::array<u32, MaxIndexAttr> arrayOffsets{};
    std::array<u32, MaxIndexAttr> arraySizes{};
    ResourceIdentity id{};
    std::shared_ptr<const GeometryVersion> version;
    uint64_t lastUsed = 0;
    bool mutableArrays = false; // RL-NX (Stage95): Reject skinned/dynamic arrays from immutable GeometryStore.
  };

  struct MatCacheEntry {
    uint64_t pipelineHash = 0;
    PipelineConfig pipeline{};
    u64 targetKey = 0;
    gfx::BindGroupRef bindGroupRef = 0;
    ResourceIdentity id{};
    std::shared_ptr<const ResolvedMaterial> version;
    std::shared_ptr<const SceneMaterialPlan> planSnapshot;
    uint64_t lastUsed = 0;
  };

  std::shared_ptr<const GeometryVersion> acquire_mesh_geometry(
      const rlnx::gxmesh::Mesh& mesh, const GXState& state,
      std::array<u32, MaxIndexAttr>& outArrayOffsets) noexcept;
  std::shared_ptr<const GeometryVersion> acquire_pass_geometry(const NativePassDraw& draw) noexcept;
  bool resolve_material_fast(const GXState& state, GXPrimitive prim, GXVtxFmt fmt,
                             std::shared_ptr<const ResolvedMaterial>& outMat,
                             ShaderConfig& outShaderConfig) noexcept;
  bool resolve_cached_material(const GXState& state, GXPrimitive prim, GXVtxFmt fmt,
                               const PipelineConfig& key, uint64_t keyHash,
                               gfx::BindGroupRef bgRef, const wgpu::BindGroup& bg,
                               std::shared_ptr<const ResolvedMaterial>& outMat,
                               ShaderConfig& outShaderConfig) noexcept;
  bool freeze_components_dedup(const GXState& state, const ShaderConfig& config, u32 targetWidth,
                               std::array<ComponentLease, 5>& outComponents) noexcept;

  uint64_t m_epoch = 1;
  uint64_t m_nextAssetId = 1;
  uint64_t m_clock = 0;
  ResourceBudget m_componentBudget;
  GeometryStore m_geometryStore;
  SceneCoordinator m_coordinator;

  struct PlanCacheEntry {
    uint64_t pipelineHash = 0;
    PipelineConfig pipeline{};
    std::shared_ptr<const SceneMaterialPlan> plan;
    uint64_t lastUsed = 0;
  };
  std::vector<GeomCacheEntry> m_geomCache;
  std::vector<MatCacheEntry> m_matCache;
  std::vector<PlanCacheEntry> m_planCache; // RL-NX (Stage94): Avoid regenerating WGSL when only texture changes.

  // Stage88/91: 1-entry MRU material cache with 5-instruction clean-state fast path.
  bool m_hasMruMat = false;
  GXPrimitive m_mruPrim = GX_TRIANGLES;
  GXVtxFmt m_mruFmt = GX_VTXFMT0;
  uint64_t m_mruMatHash = 0;
  u64 m_mruTargetKey = 0;
  uint64_t m_mruBindGen = 0;
  PipelineConfig m_mruPipeline{};
  ShaderConfig m_mruShaderConfig{};
  ShaderInfo m_mruShaderInfo{}; // RL-NX (Stage158): Cached ShaderInfo for DirtyTextures-only fast path.
  std::shared_ptr<const ResolvedMaterial> m_mruResolved;

  // Last-frozen component versions for O(1) cross-draw deduplication.
  std::shared_ptr<const ViewVersion> m_lastView;
  std::shared_ptr<const MaterialVersion> m_lastMaterial;
  std::shared_ptr<const InstanceVersion> m_lastInstance;
  std::shared_ptr<const LightVersion> m_lastLight;
  std::shared_ptr<const DrawVersion> m_lastDraw;

  // Stage89: In-place change-detection state to avoid per-draw 3.5 KB ComponentCapture copies.
  u32 m_lastViewTargetWidth = 0;
  bool m_lastViewFogRange = false;
  Mat4x4<float> m_lastRawProj{};
  std::array<float, 5> m_lastProjScales{};
  FogState m_lastRawFog{};
  uint64_t m_lastMatCompBindGen = 0;
  uint64_t m_lastLightsGen = 0; // RL-NX (Stage118): O(1) light change check skips 640B memcmp per draw.
  std::array<TexCoordScale, MaxTexCoord> m_lastTexCoordScales{};
  std::array<IndTexMtxInfo, MaxIndTexMtxs> m_lastIndTexMtxs{};
  u8 m_lastDrawLineMode = 0xFF;

  std::unique_ptr<SceneBatch> m_pendingBatch;
  gfx::Range m_lastImmVertRange{};
  bool m_hasImmTail = false;
  bool m_shutDown = false;
};

} // namespace aurora::gx::scene
