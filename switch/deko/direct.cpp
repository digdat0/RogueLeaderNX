// SFA-NX direct renderer, phase 1 step 1: see direct.h. Records into the frame encoder's native
// command list (kd::Commands) in the order Aurora encodes, so passes recorded here and passes
// recorded through the WebGPU entry points interleave correctly within one encoder.
#include "direct.h"

#include "backend_internal.h"

#include <atomic>
#include <bit> // RL-NX: Compare blend constants by their exact float representation.
#include <deque> // RL-NX (Stage106): Stable-address pass-owned retention for zero-shared_ptr GxCommand/BatchDraw.

namespace {
// RL-NX: NATIVE GX starts off until the retail hardware A/B is complete.
std::atomic_bool g_direct{false};
std::atomic_bool g_objectCache{false}; // RL-NX: NATIVE CACHE snapshots its setting per pass.

// The pass being recorded (render worker only).
struct DirectPass {
  std::shared_ptr<kd::Commands> commands;
  std::shared_ptr<kd::Group> uniforms;
  std::shared_ptr<kd::Group> sceneUniforms; // RL-NX: Retained until recorded commands retire.
  std::shared_ptr<kd::Group> sceneTransientStorage; // RL-NX (Stage94): Bindings 0:0, 0:1, 0:2 for transient scene draws.
  std::shared_ptr<kd::Buffer> index;
  wgpu::TextureView target;
  std::string label;
  uint64_t gxDraws = 0; // RL-NX: Includes destination-alpha prepass draws.
  uint64_t clears = 0; // RL-NX: EFB partial-clear draw count.
  // RL-NX: One retained tuple bounds the cache and prevents handle reuse during the pass.
  bool cacheObjects = false;
  WGPURenderPipeline mainHandle = nullptr, preHandle = nullptr;
  WGPUBindGroup textureHandle = nullptr;
  const std::shared_ptr<kd::Pipeline>* mainPipeline = nullptr;
  const std::shared_ptr<kd::Pipeline>* prePipeline = nullptr;
  const std::shared_ptr<kd::Group>* textureGroup = nullptr;
  // RL-NX (Stage106): Pass-owned retention (stable addresses via deque, moved into end_pass lambda).
  // Eliminates all per-draw shared_ptr copies/destructors and wgpuAddRef/Release on cache hits.
  std::deque<std::shared_ptr<kd::Pipeline>> retainedPipes;
  std::deque<std::shared_ptr<kd::Group>> retainedGroups;
  std::deque<std::shared_ptr<kd::Buffer>> retainedBuffers;
  std::vector<wgpu::RenderPipeline> retainedPipeOwners;
  std::vector<wgpu::BindGroup> retainedTexOwners;
  std::vector<wgpu::Buffer> retainedBufOwners; // RL-NX (Stage107): Keep indexOverride handles live for pass-local bufCache.
  // RL-NX (Stage107): Larger 8-probe open-addressed caches (512 pipes, 1024 bind groups, 256 buffers) eliminate Hoth evictions & mutex/hash lookups.
  static constexpr size_t kPipeCacheSize = 512;
  static constexpr size_t kTexCacheSize = 1024;
  static constexpr size_t kBufCacheSize = 256;
  struct PipeSlot { WGPURenderPipeline handle = nullptr; const std::shared_ptr<kd::Pipeline>* ptr = nullptr; };
  struct TexSlot { WGPUBindGroup handle = nullptr; const std::shared_ptr<kd::Group>* ptr = nullptr; };
  struct BufSlot { WGPUBuffer handle = nullptr; const std::shared_ptr<kd::Buffer>* ptr = nullptr; };
  std::array<PipeSlot, kPipeCacheSize> pipeCache{};
  std::array<TexSlot, kTexCacheSize> texCache{};
  std::array<BufSlot, kBufCacheSize> bufCache{};
  uint64_t cacheHits = 0, cacheMisses = 0;
  bool blendKnown = false; // RL-NX: Clear draws invalidate the GX zero-RGB blend constant.
  float blendAlpha = 0.f;
  uint64_t blendSkips = 0; // RL-NX: Redundant native blend-constant commands omitted.
} g_pass;

// RL-NX (Stage117): Mix upper+lower pointer bits to avoid Dawn heap-pointer clustering in open-addressed caches.
inline size_t direct_ptr_hash(const void* h) noexcept {
  const uintptr_t b = reinterpret_cast<uintptr_t>(h);
  return (b >> 5) ^ (b >> 15);
}
inline const std::shared_ptr<kd::Pipeline>* pipe_cache_find(WGPURenderPipeline h) noexcept {
  const size_t mask = DirectPass::kPipeCacheSize - 1;
  const size_t idx = direct_ptr_hash(h) & mask;
  for (size_t p = 0; p < 8; ++p) {
    const auto& s = g_pass.pipeCache[(idx + p) & mask];
    if (s.handle == h) return s.ptr;
    if (!s.handle) return nullptr;
  }
  return nullptr;
}
inline void pipe_cache_insert(WGPURenderPipeline h, const std::shared_ptr<kd::Pipeline>* ptr) noexcept {
  const size_t mask = DirectPass::kPipeCacheSize - 1;
  const size_t idx = direct_ptr_hash(h) & mask;
  for (size_t p = 0; p < 8; ++p) {
    auto& s = g_pass.pipeCache[(idx + p) & mask];
    if (!s.handle || s.handle == h) { s = {h, ptr}; return; }
  }
  g_pass.pipeCache[idx] = {h, ptr};
}
inline const std::shared_ptr<kd::Group>* tex_cache_find(WGPUBindGroup h) noexcept {
  const size_t mask = DirectPass::kTexCacheSize - 1;
  const size_t idx = direct_ptr_hash(h) & mask;
  for (size_t p = 0; p < 8; ++p) {
    const auto& s = g_pass.texCache[(idx + p) & mask];
    if (s.handle == h) return s.ptr;
    if (!s.handle) return nullptr;
  }
  return nullptr;
}
inline void tex_cache_insert(WGPUBindGroup h, const std::shared_ptr<kd::Group>* ptr) noexcept {
  const size_t mask = DirectPass::kTexCacheSize - 1;
  const size_t idx = direct_ptr_hash(h) & mask;
  for (size_t p = 0; p < 8; ++p) {
    auto& s = g_pass.texCache[(idx + p) & mask];
    if (!s.handle || s.handle == h) { s = {h, ptr}; return; }
  }
  g_pass.texCache[idx] = {h, ptr};
}
inline const std::shared_ptr<kd::Buffer>* buf_cache_find(WGPUBuffer h) noexcept {
  const size_t mask = DirectPass::kBufCacheSize - 1;
  const size_t idx = direct_ptr_hash(h) & mask;
  for (size_t p = 0; p < 8; ++p) {
    const auto& s = g_pass.bufCache[(idx + p) & mask];
    if (s.handle == h) return s.ptr;
    if (!s.handle) return nullptr;
  }
  return nullptr;
}
inline void buf_cache_insert(WGPUBuffer h, const std::shared_ptr<kd::Buffer>* ptr) noexcept {
  const size_t mask = DirectPass::kBufCacheSize - 1;
  const size_t idx = direct_ptr_hash(h) & mask;
  for (size_t p = 0; p < 8; ++p) {
    auto& s = g_pass.bufCache[(idx + p) & mask];
    if (!s.handle || s.handle == h) { s = {h, ptr}; return; }
  }
  g_pass.bufCache[idx] = {h, ptr};
}

// The adapter's record for a bind group handle, or null if the handle is null or already released.
std::shared_ptr<kd::Group> group_or_null(WGPUBindGroup h) {
  if (!h)
    return nullptr;
  auto it = kd::groups.find(h);
  return it == kd::groups.end() ? nullptr : it->second;
}
}  // namespace

extern "C" void aurora_set_direct_renderer(bool on) { g_direct.store(on, std::memory_order_relaxed); }
extern "C" bool aurora_direct_renderer(void) { return g_direct.load(std::memory_order_relaxed); }

extern "C" void aurora_set_native_cache(bool on) { g_objectCache.store(on, std::memory_order_relaxed); } // RL-NX:
extern "C" bool aurora_native_cache() { return g_objectCache.load(std::memory_order_relaxed); } // RL-NX:

namespace kd::direct {

// RL-NX (Stage106): Raw pointers into pass-retained deques make GxCommand & BatchDraw trivially destructible (0 shared_ptr ops/draw).
struct GxCommand {
  const std::shared_ptr<Pipeline>* main;
  const std::shared_ptr<Pipeline>* pre;
  const std::shared_ptr<Group>* tex;
  std::array<uint8_t, kImmediateBytes> imm;
  uint32_t immBytes, uniformOffset;
  bool sceneConstants; // RL-NX: The replay offset count matches its pipeline layout.
  std::array<uint32_t,5> constantOffsets;
  uint64_t indexOffset;
  uint32_t vtx, idx, instances;
  bool bindTextures, blend;
  float alpha;

  // RL-NX (Stage118): Zero-shared_ptr replay using state.fastPipeline/fastGroups/fastIndex.
  void replay(const std::shared_ptr<Pipeline>*& curPipe, const std::shared_ptr<Group>*& curTex, bool& hasTex) const {
    // Same order and effect as gx::render through the WebGPU entry points.
    if (immBytes) {
      std::memcpy(state.immediates.data(), imm.data(), immBytes);
      state.immediatesDirty = true;
    }
    auto& u = state.groups[1];
    u.offsets = {}; // RL-NX: Mixed layouts must not inherit dynamic offsets.
    if (sceneConstants) std::copy(constantOffsets.begin(),constantOffsets.end(),u.offsets.begin());
    else u.offsets[0] = uniformOffset; // RL-NX: Match SetBindGroup and clear other dynamic offsets.
    if (bindTextures) { // RL-NX: A null replacement can explicitly clear group 2.
      if (!hasTex || tex != curTex) {
        state.fastGroups[2] = tex ? tex->get() : nullptr;
        state.groups[2].offsets = {};
        curTex = tex;
        hasTex = true;
      }
    }
    state.indexOffset = indexOffset;
    state.indexFormat = DkIdxFormat_Uint16;
    if (blend)
      dkCmdBufSetBlendConst(swdk::R.cmd, 0.f, 0.f, 0.f, alpha);
    const auto issue = [&] {
      if (idx == 0)
        draw(false, vtx, instances, 0, 0, 0);
      else
        draw(true, idx, instances, 0, 0, 0);
    };
    if (pre) {
      if (curPipe != pre) { state.fastPipeline = pre->get(); curPipe = pre; }
      issue();
    }
    if (curPipe != main) { state.fastPipeline = main->get(); curPipe = main; }
    issue();
  }
};

// RL-NX (Stage91/106): Trivially-destructible flat GX draw batch eliminates per-draw shared_ptr refcount traffic.
struct BatchDraw {
  GxCommand cmd;
  const std::shared_ptr<Group>* storage;
  const std::shared_ptr<Buffer>* index;
};
static_assert(std::is_trivially_destructible_v<BatchDraw>);
static std::vector<BatchDraw> g_gxBatch;

static void flush_gx_batch() {
  if (g_gxBatch.empty()) return;
  auto batch = std::move(g_gxBatch);
  g_gxBatch.clear();
  g_pass.commands->emplace_back([batch = std::move(batch),
                                 legacyUniforms = g_pass.uniforms,
                                 sceneUniforms = g_pass.sceneUniforms,
                                 sceneTransient = g_pass.sceneTransientStorage,
                                 passIndex = g_pass.index,
                                 cacheObjects = g_pass.cacheObjects] {
    // RL-NX (Stage118): Run entire GX batch with raw non-owning state pointers (zero shared_ptr ops/draw).
    Group* const priorStorage = state.groups[0].group.get();
    Group* const priorUniforms = state.groups[1].group.get();
    Buffer* const priorIndex = state.index.get();
    state.fastPipeline = state.pipeline.get();
    for (size_t i = 0; i < 4; ++i) state.fastGroups[i] = state.groups[i].group.get();
    state.fastIndex = priorIndex;
    state.fastReplay = true;
    const std::shared_ptr<Pipeline>* curPipe = nullptr;
    const std::shared_ptr<Group>* curTex = nullptr;
    bool hasTex = false;
    for (const auto& e : batch) {
      const auto& c = e.cmd;
      state.fastGroups[1] = c.sceneConstants ? sceneUniforms.get() : legacyUniforms.get();
      // RL-NX (Stage94): Transient scene draws bind sceneTransient (0:0, 0:1, 0:2) so fogRange never faults.
      state.fastGroups[0] = e.storage ? e.storage->get()
                                      : (c.sceneConstants && sceneTransient ? sceneTransient.get() : priorStorage);
      state.fastIndex = e.index ? e.index->get() : (cacheObjects ? priorIndex : passIndex.get());
      c.replay(curPipe, curTex, hasTex);
    }
    state.fastReplay = false;
    if (curPipe) state.pipeline = *curPipe;
    if (hasTex) state.groups[2] = {curTex ? *curTex : std::shared_ptr<Group>{}, {}};
  });
}

// RL-NX (Stage79): The allocation transfers this lease to fence-delayed memory destruction.
void retain_buffer_lifetime(WGPUBuffer buffer, std::shared_ptr<const void> lifetime) {
  Lock lock(mutex);
  auto native = required(buffers, buffer, __func__);
  if (native->active->resourceLifetime) swdk::fatal("native asset buffer already has a lifetime");
  native->active->resourceLifetime = std::move(lifetime);
}

// Starts recording a pass into the encoder's command list. The shared_ptrs captured here keep the
// targets, uniform buffer and index buffer alive until the frame is replayed.
void begin_pass(WGPUCommandEncoder encoder, const PassDesc& desc, const PassResources& res) {
  Lock l(mutex);
  if (g_pass.commands)
    swdk::fatal("direct: pass begun inside a pass");
  g_pass.cacheObjects = aurora_native_cache(); // RL-NX: A live toggle takes effect at the next pass.
  g_gxBatch.clear();
  g_gxBatch.reserve(256);
  // RL-NX (Stage120): Pre-reserve pass owner vectors once to eliminate per-pass dlmalloc/AddRef realloc churn.
  if (g_pass.retainedPipeOwners.capacity() < 256) g_pass.retainedPipeOwners.reserve(256);
  if (g_pass.retainedTexOwners.capacity() < 512) g_pass.retainedTexOwners.reserve(512);
  if (g_pass.retainedBufOwners.capacity() < 128) g_pass.retainedBufOwners.reserve(128);
  g_pass.commands = required(encoders, encoder, __func__);
  g_pass.uniforms = group_or_null(res.uniformGroup);
  g_pass.sceneUniforms = group_or_null(res.sceneConstantGroup); // RL-NX:
  g_pass.sceneTransientStorage = group_or_null(res.sceneTransientGroup); // RL-NX (Stage94):
  auto ib = buffers.find(res.indexBuffer);
  g_pass.index = ib == buffers.end() ? nullptr : ib->second;
  g_pass.target = keep(desc.color);
  g_pass.label = desc.label ? desc.label : "";
  auto depth = desc.depth ? keep(desc.depth) : wgpu::TextureView{};
  const std::array<float, 4> c{desc.clearValue[0], desc.clearValue[1], desc.clearValue[2], desc.clearValue[3]};
  g_pass.commands->emplace_back([view = g_pass.target, depth, c, clear = desc.clearColor,
                                 clearDepth = desc.clearDepth && desc.depth, z = desc.depthClearValue] {
    begin_pass_native(view, depth, clear, c, clearDepth, z);
  });
  // encoding.cpp render_pass: group 0 and the empty texture group for the whole pass.
  // RL-NX: Eligible direct passes contain GX and clear draws, both of which share these buffers.
  g_pass.commands->emplace_back([s = group_or_null(res.staticGroup), e = group_or_null(res.emptyTextures),
                                 uniforms = g_pass.cacheObjects ? g_pass.uniforms : nullptr,
                                 index = g_pass.cacheObjects ? g_pass.index : nullptr,
                                 cache = g_pass.cacheObjects] {
    state.groups[0] = {s, {}};
    state.groups[2] = {e, {}};
    if (cache) {
      state.groups[1] = {uniforms, {}};
      state.index = index;
      state.indexOffset = 0;
      state.indexFormat = DkIdxFormat_Uint16;
    }
  });
}

void set_viewport(float x, float y, float w, float h, float minDepth, float maxDepth) {
  flush_gx_batch();
  g_pass.commands->emplace_back([v = DkViewport{x, y, w, h, minDepth, maxDepth}] {
    state.viewport = v;
    dkCmdBufSetViewports(swdk::R.cmd, 0, &v, 1);
  });
}

void set_scissor(uint32_t x, uint32_t y, uint32_t w, uint32_t h) {
  flush_gx_batch();
  g_pass.commands->emplace_back([s = DkScissor{x, y, w, h}] {
    state.scissor = s;
    dkCmdBufSetScissors(swdk::R.cmd, 0, &s, 1);
  });
}

// Records one GX draw. Objects are looked up once here, under `mutex`; the recorded closure then
// replays without any lookup. A draw whose pipeline or textures were released in the meantime is
// dropped, the same as a draw whose pipeline is still compiling.
void gx_draw(const GxDraw& d) {
  if (d.immediateBytes > kImmediateBytes)
    swdk::fatal("direct: immediate data %u bytes (limit %u)", d.immediateBytes, kImmediateBytes);
  const std::shared_ptr<Pipeline>* mainPtr = nullptr;
  const std::shared_ptr<Pipeline>* prePtr = nullptr;
  const std::shared_ptr<Group>* texPtr = nullptr;
  // RL-NX (Stage106): 1-entry MRU check, then O(1) open-addressed pipeCache(128)/texCache(256) with zero shared_ptr copies.
  const bool cached = g_pass.cacheObjects && g_pass.mainPipeline && g_pass.mainHandle == d.main &&
      g_pass.preHandle == d.prepass && (!d.bindTextures || g_pass.textureHandle == d.textures);
  if (cached) {
    mainPtr = g_pass.mainPipeline;
    prePtr = g_pass.prePipeline;
    if (d.bindTextures) texPtr = g_pass.textureGroup;
    ++g_pass.cacheHits;
  } else {
    bool needMain = true, needPre = (d.prepass != nullptr), needTex = (d.textures != nullptr);
    if (g_pass.cacheObjects) {
      if (g_pass.mainPipeline && g_pass.mainHandle == d.main) { mainPtr = g_pass.mainPipeline; needMain = false; }
      else if (auto* p = pipe_cache_find(d.main)) { mainPtr = p; needMain = false; }
      if (needPre) {
        if (g_pass.prePipeline && g_pass.preHandle == d.prepass) { prePtr = g_pass.prePipeline; needPre = false; }
        else if (auto* p = pipe_cache_find(d.prepass)) { prePtr = p; needPre = false; }
      }
      if (needTex) {
        if (g_pass.textureHandle == d.textures && g_pass.textureGroup) { texPtr = g_pass.textureGroup; needTex = false; }
        else if (auto* t = tex_cache_find(d.textures)) { texPtr = t; needTex = false; }
      }
    }
    if (!needMain && !needPre && !needTex) {
      ++g_pass.cacheHits;
      g_pass.mainHandle = d.main;
      g_pass.preHandle = d.prepass;
      g_pass.mainPipeline = mainPtr;
      g_pass.prePipeline = prePtr;
      if (d.bindTextures) {
        g_pass.textureHandle = d.textures;
        g_pass.textureGroup = texPtr;
      }
    } else {
      std::shared_ptr<Pipeline> main, pre;
      std::shared_ptr<Group> tex;
      {
        Lock l(mutex);
        if (needMain) {
          auto it = pipelines.find(d.main);
          if (it == pipelines.end())
            return;  // released since Aurora resolved it: skip, as for a pipeline still compiling
          main = it->second;
        }
        if (needPre) {
          auto pit = pipelines.find(d.prepass);
          if (pit == pipelines.end())
            return;
          pre = pit->second;
        }
        if (needTex && !(tex = group_or_null(d.textures)))
          return;
      }
      if (needMain) {
        g_pass.retainedPipes.push_back(std::move(main));
        mainPtr = &g_pass.retainedPipes.back();
        if (g_pass.cacheObjects) {
          wgpuRenderPipelineAddRef(d.main);
          g_pass.retainedPipeOwners.push_back(wgpu::RenderPipeline::Acquire(d.main));
          pipe_cache_insert(d.main, mainPtr);
        }
      }
      if (needPre) {
        g_pass.retainedPipes.push_back(std::move(pre));
        prePtr = &g_pass.retainedPipes.back();
        if (g_pass.cacheObjects) {
          wgpuRenderPipelineAddRef(d.prepass);
          g_pass.retainedPipeOwners.push_back(wgpu::RenderPipeline::Acquire(d.prepass));
          pipe_cache_insert(d.prepass, prePtr);
        }
      }
      if (needTex) {
        g_pass.retainedGroups.push_back(std::move(tex));
        texPtr = &g_pass.retainedGroups.back();
        if (g_pass.cacheObjects) {
          wgpuBindGroupAddRef(d.textures);
          g_pass.retainedTexOwners.push_back(wgpu::BindGroup::Acquire(d.textures));
          tex_cache_insert(d.textures, texPtr);
        }
      }
      if (g_pass.cacheObjects) {
        ++g_pass.cacheMisses;
        g_pass.mainHandle = d.main;
        g_pass.preHandle = d.prepass;
        g_pass.mainPipeline = mainPtr;
        g_pass.prePipeline = prePtr;
        if (d.bindTextures) {
          g_pass.textureHandle = d.textures;
          g_pass.textureGroup = texPtr;
        }
      }
    }
  }
  g_pass.gxDraws += prePtr ? 2 : 1; // RL-NX: Count recorded draws for replay evidence.
  // RL-NX: GX constants are zero RGB plus alpha; clear draws force the next explicit restore.
  bool recordBlend = d.blendConstant;
  if (g_pass.cacheObjects && recordBlend) {
    if (g_pass.blendKnown && std::bit_cast<uint32_t>(g_pass.blendAlpha) == std::bit_cast<uint32_t>(d.blendAlpha)) {
      recordBlend = false;
      ++g_pass.blendSkips;
    } else {
      g_pass.blendKnown = true;
      g_pass.blendAlpha = d.blendAlpha;
    }
  }
  const std::shared_ptr<Group>* storagePtr = nullptr;
  const std::shared_ptr<Buffer>* indexPtr = nullptr;
  if (d.sceneConstants && (d.storageOverride || d.indexOverride)) {
    // RL-NX (Stage107): Cache scene storageOverride & indexOverride in pass-local texCache/bufCache (zero mutex/hash on hits).
    bool needStorage = (d.storageOverride != nullptr);
    bool needIndex = (d.indexOverride != nullptr);
    if (g_pass.cacheObjects) {
      if (needStorage) {
        if (auto* t = tex_cache_find(d.storageOverride)) { storagePtr = t; needStorage = false; }
      }
      if (needIndex) {
        if (auto* b = buf_cache_find(d.indexOverride)) { indexPtr = b; needIndex = false; }
      }
    }
    if (needStorage || needIndex) {
      std::shared_ptr<Group> storage;
      std::shared_ptr<Buffer> index;
      {
        Lock lock(mutex);
        if (needStorage) storage = required(groups, d.storageOverride, __func__);
        if (needIndex) index = required(buffers, d.indexOverride, __func__);
      }
      if (storage) {
        g_pass.retainedGroups.push_back(std::move(storage));
        storagePtr = &g_pass.retainedGroups.back();
        if (g_pass.cacheObjects) {
          wgpuBindGroupAddRef(d.storageOverride);
          g_pass.retainedTexOwners.push_back(wgpu::BindGroup::Acquire(d.storageOverride));
          tex_cache_insert(d.storageOverride, storagePtr);
        }
      }
      if (index) {
        g_pass.retainedBuffers.push_back(std::move(index));
        indexPtr = &g_pass.retainedBuffers.back();
        if (g_pass.cacheObjects) {
          wgpuBufferAddRef(d.indexOverride);
          g_pass.retainedBufOwners.push_back(wgpu::Buffer::Acquire(d.indexOverride));
          buf_cache_insert(d.indexOverride, indexPtr);
        }
      }
    }
  }
  // RL-NX (Stage118): Emplace directly into g_gxBatch and copy only immediateBytes (avoids 64B zero-init + double copy).
  auto& slot = g_gxBatch.emplace_back();
  auto& cmd = slot.cmd;
  cmd.main = mainPtr;
  cmd.pre = prePtr;
  cmd.tex = texPtr;
  if (d.immediateBytes)
    std::memcpy(cmd.imm.data(), d.immediates, d.immediateBytes);
  cmd.immBytes = d.immediateBytes;
  cmd.uniformOffset = d.uniformOffset;
  cmd.sceneConstants = d.sceneConstants;
  cmd.constantOffsets = d.constantOffsets;
  cmd.indexOffset = d.indexOffset;
  cmd.vtx = d.vtxCount;
  cmd.idx = d.indexCount;
  cmd.instances = d.instanceCount;
  cmd.bindTextures = d.bindTextures;
  cmd.blend = recordBlend;
  cmd.alpha = d.blendAlpha;
  slot.storage = storagePtr;
  slot.index = indexPtr;
}

// Records a clear draw (see ClearDraw).
void clear_draw(const ClearDraw& d) {
  flush_gx_batch();
  std::shared_ptr<Pipeline> p;
  {
    Lock l(mutex);
    auto it = pipelines.find(d.pipeline);
    if (it == pipelines.end())
      return;
    p = it->second;
  }
  g_pass.blendKnown = false; // RL-NX: clear_draw writes a full RGBA blend constant.
  ++g_pass.clears; // RL-NX: Count the clear separately from GX geometry.
  g_pass.commands->emplace_back([p = std::move(p), c = std::array<float, 4>{d.color[0], d.color[1], d.color[2], d.color[3]},
                                 v = DkViewport{d.viewport[0], d.viewport[1], d.viewport[2], d.viewport[3],
                                                d.viewport[4], d.viewport[5]},
                                 s = DkScissor{d.scissor[0], d.scissor[1], d.scissor[2], d.scissor[3]}] {
    // clear::render: pipeline, blend constant, full-target viewport at the clear depth, scissor, 3 vertices.
    state.pipeline = p;
    dkCmdBufSetBlendConst(swdk::R.cmd, c[0], c[1], c[2], c[3]);
    state.viewport = v;
    dkCmdBufSetViewports(swdk::R.cmd, 0, &v, 1);
    state.scissor = s;
    dkCmdBufSetScissors(swdk::R.cmd, 0, &s, 1);
    draw(false, 3, 1, 0, 0, 0);
  });
}

// Records the end of the pass (which also stamps GPU timing) and forgets the pass.
void end_pass() {
  flush_gx_batch();
  // RL-NX (Stage106): Move pass-retained deques into end_pass lambda so raw pointers in GxCommand stay valid through replay.
  g_pass.commands->emplace_back([target = std::move(g_pass.target), label = std::move(g_pass.label),
                                 retainedPipes = std::move(g_pass.retainedPipes),
                                 retainedGroups = std::move(g_pass.retainedGroups),
                                 retainedBuffers = std::move(g_pass.retainedBuffers),
                                 draws = g_pass.gxDraws, clears = g_pass.clears,
                                 cache = g_pass.cacheObjects, hits = g_pass.cacheHits,
                                 misses = g_pass.cacheMisses, blendSkips = g_pass.blendSkips] { // RL-NX: Replay records cache coverage.
    end_pass_native(target, label);
    static unsigned long long passes = 0;
    static unsigned long long totalDraws = 0;
    static unsigned long long totalClears = 0;
    static bool loggedHeavy = false;
    ++passes;
    totalDraws += draws;
    totalClears += clears;
    static unsigned long long totalHits = 0, totalMisses = 0, totalBlendSkips = 0; // RL-NX:
    totalHits += hits;
    totalMisses += misses;
    totalBlendSkips += blendSkips; // RL-NX:
    const bool firstHeavy = !loggedHeavy && draws >= 256; // RL-NX: Include the first geometry-heavy pass.
    loggedHeavy |= firstHeavy;
    if (passes <= 4 || firstHeavy || (passes % 1024) == 0) {
      swdk::dklog("[native-gx] passes=%llu draws=%llu clears=%llu pass_draws=%llu pass_clears=%llu last=%s",
                  passes, totalDraws, totalClears, (unsigned long long)draws, (unsigned long long)clears,
                  label.c_str());
      if (cache) {
        swdk::dklog("[native-cache] hits=%llu misses=%llu pass_hits=%llu pass_misses=%llu pass_bindings=%llu blend_skips=%llu",
                    totalHits, totalMisses, (unsigned long long)hits, (unsigned long long)misses,
                    (unsigned long long)(hits + misses), totalBlendSkips); // RL-NX: Draws sharing pass resources.
      }
    }
  });
  // RL-NX (Stage120): Clear owner vectors outside kd::mutex while keeping heap capacity across passes.
  g_pass.retainedPipeOwners.clear();
  g_pass.retainedTexOwners.clear();
  g_pass.retainedBufOwners.clear();
  g_pass.pipeCache = {};
  g_pass.texCache = {};
  g_pass.bufCache = {};
  g_pass.mainHandle = nullptr;
  g_pass.preHandle = nullptr;
  g_pass.textureHandle = nullptr;
  g_pass.mainPipeline = nullptr;
  g_pass.prePipeline = nullptr;
  g_pass.textureGroup = nullptr;
  g_pass.cacheHits = 0;
  g_pass.cacheMisses = 0;
  g_pass.gxDraws = 0;
  g_pass.clears = 0;
  g_pass.blendKnown = false;
  g_pass.blendAlpha = 0.f;
  g_pass.blendSkips = 0;
  g_pass.commands = nullptr;
  {
    Lock l(mutex);  // the shared_ptrs below are also referenced from maps other threads change
    g_pass.uniforms.reset();
    g_pass.sceneUniforms.reset();
    g_pass.sceneTransientStorage.reset();
    g_pass.index.reset();
  }
}

}  // namespace kd::direct
