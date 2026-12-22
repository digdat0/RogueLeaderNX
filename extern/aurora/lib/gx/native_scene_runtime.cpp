// RL-NX (Stage87/88): Live Core 0 native scene runtime implementation.
// Stage88 adds indexed-array persistent GPU geometry (covering 3D models across all levels)
// and XXH3-hashed / MRU material & geometry caches without mutating legacy sDrawCache state.
#include "native_scene_runtime.hpp"
#include "native_translator.hpp"
#include "texture.hpp"
#include "../gfx/resource_cache.hpp"
#include <xxhash.h>
#include <algorithm>
#include <atomic>
#include <cstring>

namespace {
std::atomic<bool> sSceneWanted{false};
std::atomic<bool> sSceneActive{false};
std::atomic<uint64_t> sSceneEpoch{1};
// [0]=batches, [1]=draws, [2]=geomHits, [3]=geomCompiles, [4]=matHits,
// [5]=matCompiles, [6]=sliceReused, [7]=sliceWrites, [8]=fallbacks, [9]=passes,
// [10]=immDraws, [11]=immMerges.
std::atomic<uint64_t> sSceneCounters[12]{};
} // namespace

extern "C" void rlnxNativeSceneSet(int on) {
  sSceneWanted.store(on != 0, std::memory_order_relaxed);
}
extern "C" int rlnxNativeSceneOn() {
  return sSceneWanted.load(std::memory_order_relaxed) ? 1 : 0;
}
extern "C" int rlnxNativeSceneActive() {
  return sSceneActive.load(std::memory_order_relaxed) ? 1 : 0;
}
extern "C" void rlnxNativeSceneBoot() {
  const bool wanted = sSceneWanted.load(std::memory_order_relaxed);
  const bool active = wanted && (rlnxGxTranslatorActive() != 0);
  sSceneActive.store(active, std::memory_order_relaxed);
  aurora::Module{"native-scene"}.info("NATIVE SCENE wanted {}, active {} (R2_NATIVE_SCENE / - menu NATIVE SCENE)",
                                      wanted ? "on" : "off", active ? "on" : "off");
}
extern "C" void rlnxNativeSceneTotals(uint64_t* out) {
  for (unsigned i = 0; i < 12; ++i) {
    out[i] = sSceneCounters[i].load(std::memory_order_relaxed);
  }
}

namespace aurora::gx::scene {
namespace {
thread_local NativeSceneRuntime* s_runtime = nullptr;
constexpr size_t kMaxGeomCache = 1024;
constexpr size_t kMaxMatCache = 1024;  // RL-NX (Stage94): 256 sets x 4 ways eliminates menu/level thrashing.
constexpr size_t kMaxPlanCache = 1024; // RL-NX (Stage94): 256 sets x 4 ways caches SceneMaterialPlan by PipelineConfig.
constexpr size_t kMaxBatchDraws = 128;
constexpr u32 kMaxPackedArrayBytes = 2u * 1024u * 1024u;

bool equal_view(const ViewComponent& a, const ViewComponent& b) noexcept {
  return std::memcmp(&a.raster, &b.raster, sizeof(a.raster)) == 0 &&
         std::memcmp(&a.scissor, &b.scissor, sizeof(a.scissor)) == 0 &&
         a.renderSize == b.renderSize && a.logicalSize == b.logicalSize &&
         std::memcmp(&a.projection, &b.projection, sizeof(a.projection)) == 0 &&
         std::memcmp(&a.depthRange, &b.depthRange, sizeof(a.depthRange)) == 0 &&
         std::memcmp(&a.fog, &b.fog, sizeof(a.fog)) == 0 &&
         a.fogRange == b.fogRange;
}
bool equal_material_comp(const MaterialComponent& a, const MaterialComponent& b) noexcept {
  return a.numTexGens == b.numTexGens &&
         a.textureViewSizes == b.textureViewSizes &&
         std::memcmp(a.kcolors.data(), b.kcolors.data(), sizeof(a.kcolors)) == 0 &&
         std::memcmp(a.scales.data(), b.scales.data(), sizeof(a.scales)) == 0 &&
         std::memcmp(a.indirect.data(), b.indirect.data(), sizeof(a.indirect)) == 0 &&
         std::memcmp(a.textures.data(), b.textures.data(), sizeof(a.textures)) == 0;
}
bool equal_instance(const InstanceComponent& a, const InstanceComponent& b) noexcept {
  return std::memcmp(&a, &b, sizeof(InstanceComponent)) == 0;
}
bool equal_light(const LightComponent& a, const LightComponent& b) noexcept {
  return std::memcmp(&a, &b, sizeof(LightComponent)) == 0;
}
bool equal_draw(const DrawComponent& a, const DrawComponent& b) noexcept {
  return std::memcmp(&a, &b, sizeof(DrawComponent)) == 0;
}
} // namespace

NativeSceneRuntime::NativeSceneRuntime(uint64_t epoch)
    : m_epoch(epoch),
      m_componentBudget(16u * 1024u * 1024u),
      m_geometryStore(epoch, 64u * 1024u * 1024u, 2048),
      m_coordinator(epoch, CoordinatorLimits{
                               .jobs = 256,
                               .draws = 4096,
                               .cacheEntries = 1024,
                               .jobBytes = 16u * 1024u * 1024u,
                               .metadataBytes = 16u * 1024u * 1024u,
                               .grain = 16,
                           }) {
  // RL-NX (Stage91): Fixed 4-way set-associative tables (256x4 geom, 64x4 mat) for O(1) lookup.
  m_geomCache.resize(kMaxGeomCache);
  m_matCache.resize(kMaxMatCache);
  m_planCache.resize(kMaxPlanCache);
}

NativeSceneRuntime::~NativeSceneRuntime() {
  shutdown();
}

NativeSceneRuntime* NativeSceneRuntime::get() noexcept {
  return s_runtime;
}

NativeSceneRuntime* NativeSceneRuntime::ensure_active() noexcept {
  if (!rlnxNativeSceneActive()) return nullptr;
  if (s_runtime) {
    if (s_runtime->m_shutDown || s_runtime->m_coordinator.failed()) return nullptr;
    return s_runtime;
  }
  const uint64_t epoch = sSceneEpoch.fetch_add(1, std::memory_order_relaxed);
  s_runtime = new NativeSceneRuntime(epoch);
  return s_runtime;
}

void NativeSceneRuntime::flush_pending() noexcept {
  if (s_runtime) s_runtime->flush_batch();
}

void NativeSceneRuntime::on_barrier() noexcept {
  if (s_runtime) s_runtime->barrier();
}

void NativeSceneRuntime::on_frame_end() noexcept {
  if (s_runtime) s_runtime->frame_end();
}

void NativeSceneRuntime::on_shutdown() noexcept {
  if (s_runtime) {
    NativeSceneRuntime* rt = s_runtime;
    s_runtime = nullptr;
    rt->shutdown();
    delete rt;
  }
}

void NativeSceneRuntime::flush_batch() noexcept {
  m_hasImmTail = false;
  if (m_shutDown || !m_pendingBatch || m_pendingBatch->draws.empty()) return;
  auto status = m_coordinator.submit(m_pendingBatch);
  if (status == BatchStatus::Pressure) {
    if (m_coordinator.trim_cache()) {
      status = m_coordinator.submit(m_pendingBatch);
    }
  }
  if (status == BatchStatus::Accepted) {
    const auto st = m_coordinator.stats();
    sSceneCounters[0].store(st.batches, std::memory_order_relaxed);
    sSceneCounters[1].store(st.draws, std::memory_order_relaxed);
    sSceneCounters[6].store(st.reused, std::memory_order_relaxed);
    sSceneCounters[7].store(st.writes, std::memory_order_relaxed);
  } else {
    sSceneCounters[8].fetch_add(1, std::memory_order_relaxed);
    m_pendingBatch.reset();
  }
}

void NativeSceneRuntime::barrier() noexcept {
  if (m_shutDown) return;
  flush_batch();
  (void)m_coordinator.barrier();
}

void NativeSceneRuntime::frame_end() noexcept {
  if (m_shutDown) return;
  flush_batch();
  m_coordinator.frame_end();
  m_hasMruMat = false;
  m_mruResolved.reset();
  m_lastView.reset();
  m_lastMaterial.reset();
  m_lastInstance.reset();
  m_lastLight.reset();
  m_lastDraw.reset();
  m_lastViewTargetWidth = 0;
  m_lastMatCompBindGen = 0;
  m_lastLightsGen = 0;
  m_lastDrawLineMode = 0xFF;
}

void NativeSceneRuntime::shutdown() noexcept {
  if (m_shutDown) return;
  m_shutDown = true;
  m_pendingBatch.reset();
  m_hasMruMat = false;
  m_mruResolved.reset();
  m_lastView.reset();
  m_lastMaterial.reset();
  m_lastInstance.reset();
  m_lastLight.reset();
  m_lastDraw.reset();
  m_lastViewTargetWidth = 0;
  m_lastMatCompBindGen = 0;
  m_lastLightsGen = 0;
  m_lastDrawLineMode = 0xFF;
  m_geomCache.clear();
  m_matCache.clear();
  m_planCache.clear();
  m_coordinator.shutdown();
}

std::shared_ptr<const GeometryVersion> NativeSceneRuntime::acquire_mesh_geometry(
    const rlnx::gxmesh::Mesh& mesh, const GXState& state,
    std::array<u32, MaxIndexAttr>& outArrayOffsets) noexcept {
  // RL-NX (Stage118): Probe m_geomCache BEFORE XXH3 hashing so known-mutable meshes bail in O(1) with zero hashing.
  const size_t geomSetBase = ((reinterpret_cast<uintptr_t>(&mesh) * 11400714819323198485ull) >> 56) * 4u;
  GeomCacheEntry* cachedEntry = nullptr;
  for (size_t w = 0; w < 4u; ++w) {
    auto& e = m_geomCache[geomSetBase + w];
    if (e.meshPtr == &mesh && e.key == mesh.key) {
      if (e.mutableArrays) {
        e.lastUsed = ++m_clock;
        return {};
      }
      cachedEntry = &e;
      break;
    }
  }

  outArrayOffsets.fill(0);
  std::array<u32, MaxIndexAttr> arraySizes{};
  u32 totalArrayBytes = 0;
  uint64_t arrayHashLo = 0x9e3779b97f4a7c15ull;
  uint64_t arrayHashHi = 0xc2b2ae3d27d4eb4full;

  // RL-NX (Stage88/Stage118): Compute packed layout and 128-bit XXH3 content fingerprint for active indexed arrays.
  for (int i = GX_VA_POS; i <= GX_VA_TEX7; ++i) {
    if (state.vtxDesc[i] != GX_INDEX8 && state.vtxDesc[i] != GX_INDEX16) continue;
    const auto& arr = state.arrays[i];
    if (!arr.data || arr.size == 0) return {};
    const u32 padded = (arr.size + 3u) & ~3u;
    if (totalArrayBytes > kMaxPackedArrayBytes || padded > kMaxPackedArrayBytes - totalArrayBytes) {
      return {};
    }
    const u32 slot = u32(i - GX_VA_POS);
    outArrayOffsets[slot] = totalArrayBytes;
    arraySizes[slot] = arr.size;
    totalArrayBytes += padded;
    const XXH128_hash_t h128 = XXH3_128bits(arr.data, arr.size);
    const uint64_t meta = (uint64_t(slot) << 40) + (uint64_t(arr.size) << 8) + uint64_t(arr.stride);
    arrayHashLo ^= h128.low64 + 0x9e3779b97f4a7c15ull + (arrayHashLo << 6) + (arrayHashLo >> 2) + meta;
    arrayHashHi ^= h128.high64 + 0xc2b2ae3d27d4eb4full + (arrayHashHi << 6) + (arrayHashHi >> 2) + meta;
  }

  // RL-NX (Stage91/95/118): O(1) 128-bit hash verification replaces redundant 2nd-pass full-buffer memcmp.
  if (cachedEntry) {
    auto& e = *cachedEntry;
    if (e.version && e.vertexCount == mesh.vertexCount && e.indexCount == mesh.indexCount &&
        e.arrayBytes == totalArrayBytes && e.arrayHashLo == arrayHashLo && e.arrayHashHi == arrayHashHi &&
        e.arrayOffsets == outArrayOffsets && e.arraySizes == arraySizes) {
      e.lastUsed = ++m_clock;
      sSceneCounters[2].fetch_add(1, std::memory_order_relaxed);
      return e.version;
    }
    if (totalArrayBytes > 0) {
      // RL-NX (Stage95): Indexed array data mutated for this mesh; keep it off immutable GeometryStore.
      e.version.reset();
      e.mutableArrays = true;
      e.lastUsed = ++m_clock;
      return {};
    }
  }

  auto buildSource = [&]() {
    auto src = std::make_unique<GeometrySource>();
    src->identity = ResourceIdentity{m_nextAssetId++, 1, m_epoch};
    src->vertices = mesh.vertices;
    src->indices.resize(mesh.indices.size() * sizeof(uint16_t));
    if (!mesh.indices.empty()) {
      std::memcpy(src->indices.data(), mesh.indices.data(), src->indices.size());
    }
    if (totalArrayBytes > 0) {
      src->arrays.assign(totalArrayBytes, 0);
      for (int i = GX_VA_POS; i <= GX_VA_TEX7; ++i) {
        const u32 slot = u32(i - GX_VA_POS);
        if (arraySizes[slot] == 0) continue;
        std::memcpy(src->arrays.data() + outArrayOffsets[slot], state.arrays[i].data,
                    arraySizes[slot]);
      }
    }
    return src;
  };

  auto res = m_geometryStore.compile(buildSource());
  if (res.status == GeometryStatus::Pressure) {
    // Evict oldest way from every set to free ~25% of GeometryStore without resizing table.
    for (size_t s = 0; s < kMaxGeomCache; s += 4u) {
      size_t victim = s;
      for (size_t w = 1; w < 4u; ++w) {
        if (m_geomCache[s + w].lastUsed < m_geomCache[victim].lastUsed) victim = s + w;
      }
      m_geomCache[victim] = {};
    }
    res = m_geometryStore.compile(buildSource());
  }
  if (res.status != GeometryStatus::Ready || !res.version) {
    return {};
  }
  sSceneCounters[3].fetch_add(1, std::memory_order_relaxed);

  GeomCacheEntry entry{&mesh, mesh.key, mesh.vertexCount, mesh.indexCount, totalArrayBytes,
                       arrayHashLo, arrayHashHi, outArrayOffsets, arraySizes,
                       res.version->source().identity, res.version, ++m_clock, false};
  size_t victim = geomSetBase;
  for (size_t w = 0; w < 4u; ++w) {
    if (!m_geomCache[geomSetBase + w].version && !m_geomCache[geomSetBase + w].mutableArrays) { victim = geomSetBase + w; break; }
    if (m_geomCache[geomSetBase + w].lastUsed < m_geomCache[victim].lastUsed) victim = geomSetBase + w;
  }
  m_geomCache[victim] = std::move(entry);
  return res.version;
}

std::shared_ptr<const GeometryVersion> NativeSceneRuntime::acquire_pass_geometry(
    const NativePassDraw& draw) noexcept {
  auto src = std::make_unique<GeometrySource>();
  ResourceIdentity id = draw.geometryId;
  if (!id.asset) id.asset = m_nextAssetId++;
  if (!id.generation) id.generation = 1;
  id.deviceEpoch = m_epoch;
  src->identity = id;
  src->vertices = draw.vertices;
  src->indices = draw.indices;
  auto res = m_geometryStore.compile(std::move(src));
  if (res.status != GeometryStatus::Ready || !res.version) return {};
  sSceneCounters[3].fetch_add(1, std::memory_order_relaxed);
  return res.version;
}

bool NativeSceneRuntime::resolve_cached_material(const GXState& state, GXPrimitive prim, GXVtxFmt fmt,
                                                 const PipelineConfig& key, uint64_t keyHash,
                                                 gfx::BindGroupRef bgRef, const wgpu::BindGroup& bg,
                                                 std::shared_ptr<const ResolvedMaterial>& outMat,
                                                 ShaderConfig& outShaderConfig) noexcept {
  const auto targetKey = gfx::get_render_target_layout().key;
  // RL-NX (Stage95): Mix bgRef + targetKey into m_matCache set index so textures sharing a PipelineConfig
  // spread across all 256 sets instead of thrashing a single 4-way set.
  const uint64_t matHash = keyHash ^ (uint64_t(bgRef) * 11400714819323198485ull) ^
                           (uint64_t(targetKey) * 14029467366897019727ull);
  const size_t matSetBase = ((matHash ^ (matHash >> 32)) & 255u) * 4u;
  for (size_t w = 0; w < 4u; ++w) {
    auto& e = m_matCache[matSetBase + w];
    if (e.version && e.pipelineHash == keyHash && e.targetKey == targetKey && e.bindGroupRef == bgRef &&
        std::memcmp(&e.pipeline, &key, sizeof(key)) == 0) {
      e.lastUsed = ++m_clock;
      outMat = e.version;
      outShaderConfig = e.planSnapshot->material.pipeline.shaderConfig;
      sSceneCounters[4].fetch_add(1, std::memory_order_relaxed);
      return true;
    }
  }
  // RL-NX (Stage94): Look up SceneMaterialPlan by PipelineConfig alone (independent of texture bindGroupRef).
  std::shared_ptr<const SceneMaterialPlan> planCopy;
  const size_t planSetBase = (keyHash & 255u) * 4u;
  for (size_t w = 0; w < 4u; ++w) {
    auto& pe = m_planCache[planSetBase + w];
    if (pe.plan && pe.pipelineHash == keyHash && std::memcmp(&pe.pipeline, &key, sizeof(key)) == 0) {
      pe.lastUsed = ++m_clock;
      planCopy = pe.plan;
      break;
    }
  }
  if (!planCopy) {
    planCopy = std::make_shared<const SceneMaterialPlan>(compile_scene_material(state, prim, fmt));
    size_t pVictim = planSetBase;
    for (size_t w = 0; w < 4u; ++w) {
      if (!m_planCache[planSetBase + w].plan) { pVictim = planSetBase + w; break; }
      if (m_planCache[planSetBase + w].lastUsed < m_planCache[pVictim].lastUsed) pVictim = planSetBase + w;
    }
    m_planCache[pVictim] = PlanCacheEntry{keyHash, key, planCopy, ++m_clock};
  }
  auto plan = std::make_unique<SceneMaterialPlan>(*planCopy);
  const ResourceIdentity id{m_nextAssetId++, 1, m_epoch};
  auto res = m_coordinator.resolve_material(id, plan, bg, false);
  if (res.status == MaterialStatus::Pressure) {
    if (m_coordinator.trim_cache() && plan) {
      res = m_coordinator.resolve_material(id, plan, bg, false);
    }
  }
  if (res.status != MaterialStatus::Ready || !res.version) {
    return false;
  }
  sSceneCounters[5].fetch_add(1, std::memory_order_relaxed);
  outMat = res.version;
  outShaderConfig = planCopy->material.pipeline.shaderConfig;
  MatCacheEntry entry{keyHash, key, targetKey, bgRef, id, res.version, std::move(planCopy), ++m_clock};
  size_t victim = matSetBase;
  for (size_t w = 0; w < 4u; ++w) {
    if (!m_matCache[matSetBase + w].version) { victim = matSetBase + w; break; }
    if (m_matCache[matSetBase + w].lastUsed < m_matCache[victim].lastUsed) victim = matSetBase + w;
  }
  m_matCache[victim] = std::move(entry);
  return true;
}

bool NativeSceneRuntime::freeze_components_dedup(const GXState& state, const ShaderConfig& config,
                                                 u32 targetWidth,
                                                 std::array<ComponentLease, 5>& outComponents) noexcept {
  const uint64_t curBindGen = texture::current_bind_generation();
  // RL-NX (Stage91/161c): 1-branch zero-memcmp fast path when no uniform/matrix/texture state changed.
  if (m_lastView && m_lastMaterial && m_lastInstance && m_lastLight && m_lastDraw &&
      (state.dirty & (DirtyUniform | DirtyUniformMtx | DirtyTextures)) == 0 &&
      m_lastViewTargetWidth == targetWidth && m_lastViewFogRange == bool(config.fogRangeEnabled) &&
      m_lastMatCompBindGen == curBindGen && m_lastDrawLineMode == config.lineMode && config.lineMode == 0) {
    outComponents = {m_lastView, m_lastMaterial, m_lastInstance, m_lastLight, m_lastDraw};
    return true;
  }
  auto nextId = [&]() { return ResourceIdentity{m_nextAssetId++, 1, m_epoch}; };

  // RL-NX (Stage89): In-place change detection skips 3.5 KB ComponentCapture on unchanged blocks.
  const std::array<float, 5> projScales{state.projXScale, state.projYScale, state.projXOffsetScale,
                                        state.projXAdd, state.projYAdd};
  const bool viewSame =
      m_lastView && m_lastViewTargetWidth == targetWidth &&
      m_lastViewFogRange == bool(config.fogRangeEnabled) &&
      m_lastProjScales == projScales &&
      std::memcmp(&m_lastView->value.raster, &state.renderViewport, sizeof(state.renderViewport)) == 0 &&
      std::memcmp(&m_lastView->value.scissor, &state.renderScissor, sizeof(state.renderScissor)) == 0 &&
      m_lastView->value.logicalSize[0] == state.logicalViewport.width &&
      m_lastView->value.logicalSize[1] == state.logicalViewport.height &&
      std::memcmp(&m_lastRawProj, &state.proj, sizeof(state.proj)) == 0 &&
      m_lastRawFog == state.fog;

  const std::array<f32, 4> viewSizes{state.renderViewport.width, state.renderViewport.height,
                                     state.logicalViewport.width, state.logicalViewport.height};
  const bool matSame =
      m_lastMaterial && m_lastMatCompBindGen == curBindGen &&
      m_lastMaterial->value.numTexGens == state.numTexGens &&
      m_lastMaterial->value.textureViewSizes == viewSizes &&
      std::memcmp(m_lastMaterial->value.kcolors.data(), state.kcolors.data(), sizeof(state.kcolors)) == 0 &&
      m_lastTexCoordScales == state.texCoordScales &&
      m_lastIndTexMtxs == state.indTexMtxs;

  const bool drawSame =
      m_lastDraw && m_lastDrawLineMode == config.lineMode && config.lineMode == 0 &&
      std::memcmp(&m_lastDraw->value.plane, &state.zFreezePlane, sizeof(state.zFreezePlane)) == 0 &&
      std::memcmp(m_lastDraw->value.nbt.data(), state.nbtCache.data(), sizeof(state.nbtCache)) == 0;

  // RL-NX (Stage118): Fast-path O(1) lightsGen check avoids 640B memcmp on every draw.
  bool lightSame = m_lastLight &&
                   ((state.lightsGen != 0 && m_lastLightsGen == state.lightsGen) ||
                    std::memcmp(m_lastLight->value.lights.data(), state.lights.data(), sizeof(state.lights)) == 0);
  if (lightSame) {
    for (u32 i = 0; i < 4; ++i) {
      if (m_lastLight->value.masks[i] != u32(state.colorChannelState[i].lightMask.to_ulong())) {
        lightSame = false;
        break;
      }
    }
  }

  bool instSame = m_lastInstance &&
                  std::memcmp(m_lastInstance->value.textures.data(), state.texMtxs.data(), sizeof(state.texMtxs)) == 0 &&
                  std::memcmp(m_lastInstance->value.postTextures.data(), state.ptTexMtxs.data(), sizeof(state.ptTexMtxs)) == 0 &&
                  std::memcmp(m_lastInstance->value.tev.data(), state.colorRegs.data(), sizeof(state.colorRegs)) == 0;
  if (instSame) {
    for (u32 i = 0; i < MaxPnMtx; ++i) {
      if (std::memcmp(&m_lastInstance->value.positions[i], &state.pnMtx[i].pos, sizeof(Mat3x4<float>)) != 0 ||
          std::memcmp(&m_lastInstance->value.normals[i], &state.pnMtx[i].nrm, sizeof(Mat3x4<float>)) != 0) {
        instSame = false;
        break;
      }
    }
  }
  if (instSame) {
    for (u32 i = 0; i < 4; ++i) {
      if (std::memcmp(&m_lastInstance->value.ambient[i], &state.colorChannelState[i].ambColor, sizeof(Vec4<f32>)) != 0 ||
          std::memcmp(&m_lastInstance->value.material[i], &state.colorChannelState[i].matColor, sizeof(Vec4<f32>)) != 0) {
        instSame = false;
        break;
      }
    }
  }

  if (!viewSame || !matSame || (!drawSame && config.lineMode != 0)) {
    ComponentCapture cap = capture_scene_components(state, config, targetWidth);
    if (!viewSame) {
      auto v = freeze_component(nextId(), std::make_unique<ViewComponent>(std::move(cap.view)), m_componentBudget);
      if (!v) return false;
      m_lastView = std::move(v);
      m_lastViewTargetWidth = targetWidth;
      m_lastViewFogRange = bool(config.fogRangeEnabled);
      m_lastRawProj = state.proj;
      m_lastProjScales = projScales;
      m_lastRawFog = state.fog;
    }
    if (!matSame) {
      auto v = freeze_component(nextId(), std::make_unique<MaterialComponent>(std::move(cap.material)), m_componentBudget);
      if (!v) return false;
      m_lastMaterial = std::move(v);
      m_lastMatCompBindGen = curBindGen;
      m_lastTexCoordScales = state.texCoordScales;
      m_lastIndTexMtxs = state.indTexMtxs;
    }
    if (!drawSame && config.lineMode != 0) {
      auto v = freeze_component(nextId(), std::make_unique<DrawComponent>(std::move(cap.draw)), m_componentBudget);
      if (!v) return false;
      m_lastDraw = std::move(v);
      m_lastDrawLineMode = config.lineMode;
    }
  }

  if (!instSame) {
    auto inst = std::make_unique<InstanceComponent>();
    for (u32 i = 0; i < MaxPnMtx; ++i) {
      inst->positions[i] = state.pnMtx[i].pos;
      inst->normals[i] = state.pnMtx[i].nrm;
    }
    inst->textures = state.texMtxs;
    inst->postTextures = state.ptTexMtxs;
    inst->tev = state.colorRegs;
    for (u32 i = 0; i < 4; ++i) {
      inst->ambient[i] = state.colorChannelState[i].ambColor;
      inst->material[i] = state.colorChannelState[i].matColor;
    }
    auto v = freeze_component(nextId(), std::move(inst), m_componentBudget);
    if (!v) return false;
    m_lastInstance = std::move(v);
  }

  if (!lightSame) {
    auto lc = std::make_unique<LightComponent>();
    lc->lights = state.lights;
    for (u32 i = 0; i < 4; ++i) {
      lc->masks[i] = u32(state.colorChannelState[i].lightMask.to_ulong());
    }
    auto v = freeze_component(nextId(), std::move(lc), m_componentBudget);
    if (!v) return false;
    m_lastLight = std::move(v);
    m_lastLightsGen = state.lightsGen;
  }

  if (!drawSame && config.lineMode == 0) {
    auto dc = std::make_unique<DrawComponent>();
    dc->plane = state.zFreezePlane;
    dc->nbt = state.nbtCache;
    auto v = freeze_component(nextId(), std::move(dc), m_componentBudget);
    if (!v) return false;
    m_lastDraw = std::move(v);
    m_lastDrawLineMode = 0;
  }

  outComponents = {m_lastView, m_lastMaterial, m_lastInstance, m_lastLight, m_lastDraw};
  return true;
}

bool NativeSceneRuntime::resolve_material_fast(const GXState& state, GXPrimitive prim, GXVtxFmt fmt,
                                               std::shared_ptr<const ResolvedMaterial>& outMat,
                                               ShaderConfig& outShaderConfig) noexcept {
  const u64 targetKey = gfx::get_render_target_layout().key;
  const uint64_t curBindGen = texture::current_bind_generation();
  // RL-NX (Stage91/158): 5-instruction clean-state MRU hit, plus DirtyTextures-only fast path
  // that skips populate_pipeline_config + XXH3_64bits + build_shader_info when DirtyPipeline == 0.
  if (m_hasMruMat && (state.dirty & DirtyPipeline) == 0 &&
      m_mruPrim == prim && m_mruFmt == fmt && m_mruTargetKey == targetKey) {
    if ((state.dirty & DirtyTextures) == 0 && m_mruBindGen == curBindGen) {
      outMat = m_mruResolved;
      outShaderConfig = m_mruShaderConfig;
      sSceneCounters[4].fetch_add(1, std::memory_order_relaxed);
      return true;
    }
    resolve_sampled_textures(m_mruShaderInfo);
    const auto bindGroups = build_bind_groups(m_mruShaderInfo);
    wgpu::BindGroup texBg = bindGroups.textureBindGroup ? gfx::find_bind_group(bindGroups.textureBindGroup) : g_emptyTextureBindGroup;
    if (!texBg) texBg = g_emptyTextureBindGroup;
    if (!texBg) return false;
    if (!resolve_cached_material(state, prim, fmt, m_mruPipeline, m_mruMatHash,
                                 bindGroups.textureBindGroup, texBg, outMat, outShaderConfig)) {
      return false;
    }
    m_mruBindGen = texture::current_bind_generation();
    m_mruShaderConfig = outShaderConfig;
    m_mruResolved = outMat;
    return true;
  }
  PipelineConfig key{};
  populate_pipeline_config(key, state, prim, fmt);
  const uint64_t keyHash = XXH3_64bits(&key, sizeof(key));
  if (m_hasMruMat && (state.dirty & DirtyTextures) == 0 && m_mruMatHash == keyHash &&
      m_mruTargetKey == targetKey && m_mruBindGen == curBindGen &&
      std::memcmp(&m_mruPipeline, &key, sizeof(key)) == 0) {
    m_mruPrim = prim;
    m_mruFmt = fmt;
    outMat = m_mruResolved;
    outShaderConfig = m_mruShaderConfig;
    sSceneCounters[4].fetch_add(1, std::memory_order_relaxed);
    return true;
  }
  const auto shaderInfo = build_shader_info(key.shaderConfig);
  resolve_sampled_textures(shaderInfo);
  const auto bindGroups = build_bind_groups(shaderInfo);
  wgpu::BindGroup texBg = bindGroups.textureBindGroup ? gfx::find_bind_group(bindGroups.textureBindGroup) : g_emptyTextureBindGroup; // RL-NX (Stage93): guard untextured draws (ref==0).
  if (!texBg) texBg = g_emptyTextureBindGroup;
  if (!texBg) return false;
  if (!resolve_cached_material(state, prim, fmt, key, keyHash,
                               bindGroups.textureBindGroup, texBg, outMat, outShaderConfig)) {
    return false;
  }
  m_hasMruMat = true;
  m_mruPrim = prim;
  m_mruFmt = fmt;
  m_mruMatHash = keyHash;
  m_mruTargetKey = targetKey;
  m_mruBindGen = texture::current_bind_generation();
  m_mruPipeline = key;
  m_mruShaderConfig = outShaderConfig;
  m_mruShaderInfo = shaderInfo; // RL-NX (Stage158)
  m_mruResolved = outMat;
  return true;
}

bool NativeSceneRuntime::try_submit_compiled_mesh(const rlnx::gxmesh::Mesh& mesh, GXState& state) noexcept {
  if (m_shutDown || m_coordinator.failed()) return false;
  const uint64_t frame = gfx::scene_recording_id();
  if (!frame) return false;
  if (mesh.vertexCount == 0 || mesh.indexCount == 0) {
    flush_batch();
    return false;
  }

  const auto fmt = static_cast<GXVtxFmt>(mesh.format);
  std::shared_ptr<const ResolvedMaterial> resolvedMat;
  ShaderConfig shaderConfig{};
  if (!resolve_material_fast(state, GX_TRIANGLES, fmt, resolvedMat, shaderConfig)) {
    flush_batch();
    sSceneCounters[8].fetch_add(1, std::memory_order_relaxed);
    return false;
  }

  std::array<u32, MaxIndexAttr> arrayOffsets{};
  auto geom = acquire_mesh_geometry(mesh, state, arrayOffsets);
  if (!geom) {
    flush_batch();
    sSceneCounters[8].fetch_add(1, std::memory_order_relaxed);
    return false;
  }

  std::array<ComponentLease, 5> comps;
  const u32 targetWidth = gfx::get_render_target_size().x;
  if (!freeze_components_dedup(state, shaderConfig, targetWidth, comps)) {
    flush_batch();
    sSceneCounters[8].fetch_add(1, std::memory_order_relaxed);
    return false;
  }

  if (m_pendingBatch && m_pendingBatch->frame != frame) {
    flush_batch();
  }
  if (!m_pendingBatch) {
    m_pendingBatch = std::make_unique<SceneBatch>();
    m_pendingBatch->frame = frame;
    m_pendingBatch->draws.reserve(32);
  }

  SceneInput input{};
  input.geometry = std::move(geom);
  input.material = std::move(resolvedMat);
  input.components = std::move(comps);
  input.immediate = DrawImmediateData{.vtxStart = 0, .currentPnMtx = state.currentPnMtx};
  input.immediate.arrayStart = arrayOffsets;
  input.indices = gfx::Range{0, u32(mesh.indices.size() * sizeof(uint16_t))};
  input.vertices = mesh.vertexCount;
  input.indexCount = mesh.indexCount;
  input.instances = 1;
  m_pendingBatch->draws.push_back(std::move(input));
  m_hasImmTail = false;

  if (m_pendingBatch->draws.size() >= kMaxBatchDraws) {
    flush_batch();
  }
  return true;
}

// RL-NX (Stage90): Transient immediate draw native path covering all remaining draws across all levels.
bool NativeSceneRuntime::try_submit_immediate_draw(GXPrimitive prim, GXVtxFmt fmt, u16 vtxCount,
                                                   gfx::Range vertRange, gfx::Range idxRange,
                                                   u32 numIndices, u32 instanceCount,
                                                   const DrawImmediateData& immediates,
                                                   GXState& state) noexcept {
  if (m_shutDown || m_coordinator.failed()) return false;
  const uint64_t frame = gfx::scene_recording_id();
  if (!frame || instanceCount == 0) return false;

  std::shared_ptr<const ResolvedMaterial> resolvedMat;
  ShaderConfig shaderConfig{};
  if (!resolve_material_fast(state, prim, fmt, resolvedMat, shaderConfig)) {
    flush_batch();
    sSceneCounters[8].fetch_add(1, std::memory_order_relaxed);
    return false;
  }

  std::array<ComponentLease, 5> comps;
  const u32 targetWidth = gfx::get_render_target_size().x;
  if (!freeze_components_dedup(state, shaderConfig, targetWidth, comps)) {
    flush_batch();
    sSceneCounters[8].fetch_add(1, std::memory_order_relaxed);
    return false;
  }

  if (m_pendingBatch && m_pendingBatch->frame != frame) {
    flush_batch();
  }
  if (!m_pendingBatch) {
    m_pendingBatch = std::make_unique<SceneBatch>();
    m_pendingBatch->frame = frame;
    m_pendingBatch->draws.reserve(32);
  }

  SceneInput input{};
  input.geometry = nullptr; // Transient frame-ring geometry
  input.material = std::move(resolvedMat);
  input.components = std::move(comps);
  input.immediate = immediates;
  input.indices = idxRange;
  input.vertices = vtxCount;
  input.indexCount = numIndices;
  input.instances = instanceCount;
  m_pendingBatch->draws.push_back(std::move(input));
  m_lastImmVertRange = vertRange;
  m_hasImmTail = (instanceCount == 1 && shaderConfig.lineMode == 0);
  sSceneCounters[10].fetch_add(1, std::memory_order_relaxed);

  if (m_pendingBatch->draws.size() >= kMaxBatchDraws) {
    flush_batch();
  }
  return true;
}

SceneInput* NativeSceneRuntime::pending_immediate_tail(u16 addVtxCount, gfx::Range& outVertRange) noexcept {
  if (!m_hasImmTail || !m_pendingBatch || m_pendingBatch->draws.empty()) return nullptr;
  auto& tail = m_pendingBatch->draws.back();
  if (tail.geometry != nullptr || tail.instances != 1) return nullptr;
  if (uint64_t(tail.vertices) + addVtxCount > 65535u) return nullptr;
  outVertRange = m_lastImmVertRange;
  return &tail;
}

void NativeSceneRuntime::commit_immediate_merge(u32 addVertBytes, gfx::Range newIdxRange,
                                                u32 addVtxCount, u32 addIndexCount) noexcept {
  if (!m_hasImmTail || !m_pendingBatch || m_pendingBatch->draws.empty()) return;
  auto& tail = m_pendingBatch->draws.back();
  m_lastImmVertRange.size += addVertBytes;
  if (tail.indices.size == 0) {
    tail.indices = newIdxRange;
  } else {
    tail.indices.size += newIdxRange.size;
  }
  tail.vertices += addVtxCount;
  tail.indexCount += addIndexCount;
  sSceneCounters[11].fetch_add(1, std::memory_order_relaxed);
}

bool NativeSceneRuntime::execute_scene_pass(const NativePassPayload& payload,
                                            const GXState& baseViewState) noexcept {
  if (m_shutDown || m_coordinator.failed()) return false;
  const uint64_t frame = gfx::scene_recording_id();
  if (!frame || payload.draws.empty()) return false;

  flush_batch();
  auto batch = std::make_unique<SceneBatch>();
  batch->frame = frame;
  batch->draws.reserve(payload.draws.size());
  const u32 targetWidth = gfx::get_render_target_size().x;

  for (const auto& d : payload.draws) {
    GXState effective = d.materialState;
    if (d.inheritViewFromGx) {
      effective.proj = baseViewState.proj;
      effective.projType = baseViewState.projType;
      effective.projXScale = baseViewState.projXScale;
      effective.projYScale = baseViewState.projYScale;
      effective.projXOffsetScale = baseViewState.projXOffsetScale;
      effective.projXAdd = baseViewState.projXAdd;
      effective.projYAdd = baseViewState.projYAdd;
      effective.logicalViewport = baseViewState.logicalViewport;
      effective.renderViewport = baseViewState.renderViewport;
      effective.logicalScissor = baseViewState.logicalScissor;
      effective.renderScissor = baseViewState.renderScissor;
      effective.fog = baseViewState.fog;
      effective.pnMtx = baseViewState.pnMtx;
      effective.currentPnMtx = baseViewState.currentPnMtx;
      effective.textures = baseViewState.textures;
      effective.loadedTextures = baseViewState.loadedTextures;
      effective.loadedTluts = baseViewState.loadedTluts;
    }

    PipelineConfig key{};
    populate_pipeline_config(key, effective, d.primitive, d.vtxFmt);
    const uint64_t keyHash = XXH3_64bits(&key, sizeof(key));
    const auto shaderInfo = build_shader_info(key.shaderConfig);
    const auto bindGroups = build_bind_groups(shaderInfo);
    wgpu::BindGroup texBg = bindGroups.textureBindGroup ? gfx::find_bind_group(bindGroups.textureBindGroup) : g_emptyTextureBindGroup; // RL-NX (Stage93): guard untextured draws (ref==0).
    if (!texBg) texBg = g_emptyTextureBindGroup;
    if (!texBg) {
      sSceneCounters[8].fetch_add(1, std::memory_order_relaxed);
      return false;
    }

    std::shared_ptr<const ResolvedMaterial> resolvedMat;
    ShaderConfig shaderConfig{};
    if (!resolve_cached_material(effective, d.primitive, d.vtxFmt, key, keyHash,
                                 bindGroups.textureBindGroup, texBg, resolvedMat, shaderConfig)) {
      sSceneCounters[8].fetch_add(1, std::memory_order_relaxed);
      return false;
    }

    auto geom = acquire_pass_geometry(d);
    if (!geom) {
      sSceneCounters[8].fetch_add(1, std::memory_order_relaxed);
      return false;
    }

    std::array<ComponentLease, 5> comps;
    if (!freeze_components_dedup(effective, shaderConfig, targetWidth, comps)) {
      sSceneCounters[8].fetch_add(1, std::memory_order_relaxed);
      return false;
    }

    SceneInput input{};
    input.geometry = std::move(geom);
    input.material = std::move(resolvedMat);
    input.components = std::move(comps);
    input.immediate = DrawImmediateData{.vtxStart = 0, .currentPnMtx = effective.currentPnMtx};
    input.indices = gfx::Range{0, u32(d.indices.size())};
    input.vertices = d.vertexCount;
    input.indexCount = d.indexCount;
    input.instances = 1;
    batch->draws.push_back(std::move(input));
  }

  auto status = m_coordinator.submit(batch);
  if (status == BatchStatus::Pressure && m_coordinator.trim_cache()) {
    status = m_coordinator.submit(batch);
  }
  if (status != BatchStatus::Accepted) {
    sSceneCounters[8].fetch_add(1, std::memory_order_relaxed);
    return false;
  }
  const auto st = m_coordinator.stats();
  sSceneCounters[0].store(st.batches, std::memory_order_relaxed);
  sSceneCounters[1].store(st.draws, std::memory_order_relaxed);
  sSceneCounters[6].store(st.reused, std::memory_order_relaxed);
  sSceneCounters[7].store(st.writes, std::memory_order_relaxed);
  sSceneCounters[9].fetch_add(1, std::memory_order_relaxed);
  return true;
}

} // namespace aurora::gx::scene
