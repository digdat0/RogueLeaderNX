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
// RL-NX (Stage126): Pointer-stable recycled chunk pool eliminates per-pass std::deque dlmalloc/dlfree churn
// and global newlib __malloc_lock contention across Core 0/1/2.
template <typename T>
struct RetainedPool {
  static constexpr size_t kBlockCap = 256;
  struct Block {
    std::array<T, kBlockCap> items{};
  };
  struct Storage {
    std::vector<std::unique_ptr<Block>> blocks;
    size_t count = 0;
  };
  Storage* s = nullptr;

  RetainedPool() = default;
  RetainedPool(RetainedPool&& o) noexcept : s(o.s) { o.s = nullptr; }
  RetainedPool& operator=(RetainedPool&& o) noexcept {
    if (this != &o) {
      recycle();
      s = o.s;
      o.s = nullptr;
    }
    return *this;
  }
  RetainedPool(const RetainedPool&) = delete;
  RetainedPool& operator=(const RetainedPool&) = delete;
  ~RetainedPool() { recycle(); }

  static std::mutex& free_mutex() {
    static std::mutex m;
    return m;
  }
  static std::vector<std::unique_ptr<Storage>>& free_list() {
    static std::vector<std::unique_ptr<Storage>> v;
    return v;
  }

  void ensure() {
    if (s) [[likely]] return;
    std::lock_guard<std::mutex> lk(free_mutex());
    auto& fl = free_list();
    if (!fl.empty()) {
      s = fl.back().release();
      fl.pop_back();
    } else {
      s = new Storage();
    }
  }

  const T* push_back(T&& v) {
    ensure();
    const size_t idx = s->count++;
    const size_t bi = idx / kBlockCap;
    const size_t ei = idx % kBlockCap;
    if (bi >= s->blocks.size()) [[unlikely]] {
      s->blocks.push_back(std::make_unique<Block>());
    }
    T& slot = s->blocks[bi]->items[ei];
    slot = std::move(v);
    return &slot;
  }

  void recycle() {
    if (!s) return;
    for (size_t i = 0; i < s->count; ++i) {
      s->blocks[i / kBlockCap]->items[i % kBlockCap] = T{};
    }
    s->count = 0;
    std::unique_ptr<Storage> owned(s);
    s = nullptr;
    std::lock_guard<std::mutex> lk(free_mutex());
    auto& fl = free_list();
    if (fl.size() < 8) {
      fl.push_back(std::move(owned));
    }
  }
};

struct DirectPass {
  std::shared_ptr<kd::Commands> commands;
  std::shared_ptr<kd::Group> uniforms;
  std::shared_ptr<kd::Group> sceneUniforms; // RL-NX: Retained until recorded commands retire.
  std::shared_ptr<kd::Group> sceneTransientStorage; // RL-NX (Stage94): Bindings 0:0, 0:1, 0:2 for transient scene draws.
  std::shared_ptr<kd::Buffer> index;
  wgpu::TextureView target;
  std::array<char, 48> label{}; // RL-NX (Stage152): fixed-size label avoids heap std::string alloc/copy per pass.
  uint64_t gxDraws = 0; // RL-NX: Includes destination-alpha prepass draws.
  uint64_t clears = 0; // RL-NX: EFB partial-clear draw count.
  // RL-NX: One retained tuple bounds the cache and prevents handle reuse during the pass.
  bool cacheObjects = false;
  WGPURenderPipeline mainHandle = nullptr, preHandle = nullptr;
  WGPUBindGroup textureHandle = nullptr;
  const std::shared_ptr<kd::Pipeline>* mainPipeline = nullptr;
  const std::shared_ptr<kd::Pipeline>* prePipeline = nullptr;
  const std::shared_ptr<kd::Group>* textureGroup = nullptr;
  const std::unique_ptr<kd::direct::DirectTexSet[]>* directTexSets = nullptr; // RL-NX (Stage133): Frame-owned DirectTexSet table.
  uint32_t directTexSetCount = 0;
  // RL-NX (Stage132): Frame-scoped pipe/tex/buf caches and retained pools persist across all
  // render passes in a frame (cleared once by direct::end_frame() after queue submit replay),
  // eliminating per-pass kd::mutex + hash lookup + wgpu*AddRef/Release churn (~1.25-1.50 ms/f on R2).
  bool blendKnown = false; // RL-NX: Clear draws invalidate the GX zero-RGB blend constant.
  float blendAlpha = 0.f;
  uint64_t blendSkips = 0; // RL-NX: Redundant native blend-constant commands omitted.
  uint64_t cacheHits = 0, cacheMisses = 0;
} g_pass;

struct DirectFrameCache {
  RetainedPool<std::shared_ptr<kd::Pipeline>> retainedPipes;
  RetainedPool<std::shared_ptr<kd::Group>> retainedGroups;
  RetainedPool<std::shared_ptr<kd::Buffer>> retainedBuffers;
  std::vector<wgpu::RenderPipeline> retainedPipeOwners;
  std::vector<wgpu::BindGroup> retainedTexOwners;
  std::vector<wgpu::Buffer> retainedBufOwners;
  static constexpr size_t kPipeCacheSize = 2048;
  static constexpr size_t kTexCacheSize = 4096;
  static constexpr size_t kBufCacheSize = 512;
  struct PipeSlot { WGPURenderPipeline handle = nullptr; const std::shared_ptr<kd::Pipeline>* ptr = nullptr; };
  struct TexSlot { WGPUBindGroup handle = nullptr; const std::shared_ptr<kd::Group>* ptr = nullptr; };
  struct BufSlot { WGPUBuffer handle = nullptr; const std::shared_ptr<kd::Buffer>* ptr = nullptr; };
  std::array<PipeSlot, kPipeCacheSize> pipeCache{};
  std::array<TexSlot, kTexCacheSize> texCache{};
  std::array<BufSlot, kBufCacheSize> bufCache{};
  std::vector<kd::State::ResolvedTexSet> resolvedTexSets; // RL-NX (Stage133): Per-frame resolved DkResHandle cache.
  bool dirty = false;
} g_frame;

// RL-NX (Stage117): Mix upper+lower pointer bits to avoid Dawn heap-pointer clustering in open-addressed caches.
inline size_t direct_ptr_hash(const void* h) noexcept {
  const uintptr_t b = reinterpret_cast<uintptr_t>(h);
  return (b >> 5) ^ (b >> 15);
}
inline const std::shared_ptr<kd::Pipeline>* pipe_cache_find(WGPURenderPipeline h) noexcept {
  const size_t mask = DirectFrameCache::kPipeCacheSize - 1;
  const size_t idx = direct_ptr_hash(h) & mask;
  for (size_t p = 0; p < 8; ++p) {
    const auto& s = g_frame.pipeCache[(idx + p) & mask];
    if (s.handle == h) return s.ptr;
    if (!s.handle) return nullptr;
  }
  return nullptr;
}
inline void pipe_cache_insert(WGPURenderPipeline h, const std::shared_ptr<kd::Pipeline>* ptr) noexcept {
  const size_t mask = DirectFrameCache::kPipeCacheSize - 1;
  const size_t idx = direct_ptr_hash(h) & mask;
  for (size_t p = 0; p < 8; ++p) {
    auto& s = g_frame.pipeCache[(idx + p) & mask];
    if (!s.handle || s.handle == h) { s = {h, ptr}; return; }
  }
  g_frame.pipeCache[idx] = {h, ptr};
}
inline const std::shared_ptr<kd::Group>* tex_cache_find(WGPUBindGroup h) noexcept {
  const size_t mask = DirectFrameCache::kTexCacheSize - 1;
  const size_t idx = direct_ptr_hash(h) & mask;
  for (size_t p = 0; p < 8; ++p) {
    const auto& s = g_frame.texCache[(idx + p) & mask];
    if (s.handle == h) return s.ptr;
    if (!s.handle) return nullptr;
  }
  return nullptr;
}
inline void tex_cache_insert(WGPUBindGroup h, const std::shared_ptr<kd::Group>* ptr) noexcept {
  const size_t mask = DirectFrameCache::kTexCacheSize - 1;
  const size_t idx = direct_ptr_hash(h) & mask;
  for (size_t p = 0; p < 8; ++p) {
    auto& s = g_frame.texCache[(idx + p) & mask];
    if (!s.handle || s.handle == h) { s = {h, ptr}; return; }
  }
  g_frame.texCache[idx] = {h, ptr};
}
inline const std::shared_ptr<kd::Buffer>* buf_cache_find(WGPUBuffer h) noexcept {
  const size_t mask = DirectFrameCache::kBufCacheSize - 1;
  const size_t idx = direct_ptr_hash(h) & mask;
  for (size_t p = 0; p < 8; ++p) {
    const auto& s = g_frame.bufCache[(idx + p) & mask];
    if (s.handle == h) return s.ptr;
    if (!s.handle) return nullptr;
  }
  return nullptr;
}
inline void buf_cache_insert(WGPUBuffer h, const std::shared_ptr<kd::Buffer>* ptr) noexcept {
  const size_t mask = DirectFrameCache::kBufCacheSize - 1;
  const size_t idx = direct_ptr_hash(h) & mask;
  for (size_t p = 0; p < 8; ++p) {
    auto& s = g_frame.bufCache[(idx + p) & mask];
    if (!s.handle || s.handle == h) { s = {h, ptr}; return; }
  }
  g_frame.bufCache[idx] = {h, ptr};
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
  uint32_t directTexSetId; // RL-NX (Stage133): 1-based index into FramePacket::directTexSets (0 => use tex).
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
    // RL-NX (Stage131): Skip immediates memcpy + stream_alloc + 2x dkCmdBufBindUniformBuffer when unchanged.
    if (immBytes && std::memcmp(state.immediates.data(), imm.data(), immBytes) != 0) {
      std::memcpy(state.immediates.data(), imm.data(), immBytes);
      state.immediatesDirty = true;
    }
    auto& u = state.groups[1];
    if (sceneConstants) {
      u.offsets = {};
      std::copy(constantOffsets.begin(), constantOffsets.end(), u.offsets.begin());
    } else {
      u.offsets[0] = uniformOffset;
      u.offsets[1] = constantOffsets[0]; // Stage137: reuse unused scene storage.
      u.offsets[2] = u.offsets[3] = u.offsets[4] = 0;
    }
    if (bindTextures) { // RL-NX: A null replacement can explicitly clear group 2.
      if (directTexSetId != 0) {
        state.fastTexSetId = directTexSetId;
        state.fastGroups[2] = nullptr;
        curTex = nullptr;
        hasTex = false;
      } else {
        state.fastTexSetId = 0;
        if (!hasTex || tex != curTex) {
          state.fastGroups[2] = tex ? tex->get() : nullptr;
          state.groups[2].offsets = {};
          curTex = tex;
          hasTex = true;
        }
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

// RL-NX (Stage91/106/124): Trivially-destructible flat GX draw batch with inline viewport/scissor (no mid-pass flushes).
struct BatchDraw {
  uint8_t kind = 0; // 0 = draw, 1 = viewport, 2 = scissor, 3 = part of the draw before (Stage173)
  GxCommand cmd;
  const std::shared_ptr<Group>* storage;
  const std::shared_ptr<Buffer>* index;
  union {
    DkViewport vp;
    DkScissor sc;
  };
};
static_assert(std::is_trivially_destructible_v<BatchDraw>);
static std::vector<BatchDraw> g_gxBatch;
// RL-NX (Stage134): Pool g_gxBatch vectors across passes/frames to eliminate 20-40x/frame 368 KiB malloc/free under __malloc_lock.
static std::mutex g_gxBatchPoolMutex;
static std::vector<std::vector<BatchDraw>> g_gxBatchPool;

static void flush_gx_batch() {
  if (g_gxBatch.empty()) return;
  auto batch = std::move(g_gxBatch);
  g_gxBatch.clear();
  g_pass.commands->emplace_back([batch = std::move(batch),
                                 legacyUniforms = g_pass.uniforms,
                                 sceneUniforms = g_pass.sceneUniforms,
                                 sceneTransient = g_pass.sceneTransientStorage,
                                 passIndex = g_pass.index,
                                 cacheObjects = g_pass.cacheObjects,
                                 directTexSets = g_pass.directTexSets,
                                 directTexSetCount = g_pass.directTexSetCount]() mutable {
    // RL-NX (Stage118/124/133): Run entire GX batch with raw non-owning state pointers + DirectTexSet bypass.
    Group* const priorStorage = state.groups[0].group.get();
    Group* const priorUniforms = state.groups[1].group.get();
    Buffer* const priorIndex = state.index.get();
    state.fastPipeline = state.pipeline.get();
    for (size_t i = 0; i < 4; ++i) state.fastGroups[i] = state.groups[i].group.get();
    state.fastIndex = priorIndex;
    if (directTexSetCount > 0) {
      if (g_frame.resolvedTexSets.size() < directTexSetCount + 1) {
        g_frame.resolvedTexSets.resize(directTexSetCount + 1);
      }
      g_frame.dirty = true;
      state.fastTexSets = directTexSets;
      state.fastResolvedTexSets = g_frame.resolvedTexSets.data();
      state.fastTexSetCount = directTexSetCount;
    } else {
      state.fastTexSets = nullptr;
      state.fastResolvedTexSets = nullptr;
      state.fastTexSetCount = 0;
    }
    state.fastTexSetId = 0;
    state.fastReplay = true;
    const std::shared_ptr<Pipeline>* curPipe = nullptr;
    const std::shared_ptr<Group>* curTex = nullptr;
    bool hasTex = false;
    for (const auto& e : batch) {
      if (e.kind == 1) [[unlikely]] {
        state.viewport = e.vp;
        dkCmdBufSetViewports(swdk::R.cmd, 0, &e.vp, 1);
        continue;
      }
      if (e.kind == 2) [[unlikely]] {
        state.scissor = e.sc;
        dkCmdBufSetScissors(swdk::R.cmd, 0, &e.sc, 1);
        continue;
      }
      const auto& c = e.cmd;
      if (e.kind == 3) { // RL-NX (Stage173): everything but the texture set is still bound
        state.fastTexSetId = c.directTexSetId;
        draw(true, c.idx, 1, c.vtx, 0, 0);
        continue;
      }
      state.fastGroups[1] = c.sceneConstants ? sceneUniforms.get() : legacyUniforms.get();
      // RL-NX (Stage94): Transient scene draws bind sceneTransient (0:0, 0:1, 0:2) so fogRange never faults.
      state.fastGroups[0] = e.storage ? e.storage->get()
                                      : (c.sceneConstants && sceneTransient ? sceneTransient.get() : priorStorage);
      state.fastIndex = e.index ? e.index->get() : (cacheObjects ? priorIndex : passIndex.get());
      c.replay(curPipe, curTex, hasTex);
    }
    state.fastReplay = false;
    state.fastTexSetId = 0;
    state.fastTexSets = nullptr;
    state.fastResolvedTexSets = nullptr;
    state.fastTexSetCount = 0;
    if (curPipe) state.pipeline = *curPipe;
    if (hasTex) state.groups[2] = {curTex ? *curTex : std::shared_ptr<Group>{}, {}};
    // RL-NX (Stage134): Recycle batch buffer capacity back to pool instead of freeing 368 KiB under __malloc_lock.
    batch.clear();
    if (batch.capacity() >= 2048) {
      std::lock_guard<std::mutex> lk(g_gxBatchPoolMutex);
      if (g_gxBatchPool.size() < 32) g_gxBatchPool.push_back(std::move(batch));
    }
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
// RL-NX (Stage152): Narrow kd::mutex to registry lookups only and merge begin_pass commands into one lambda.
void begin_pass(WGPUCommandEncoder encoder, const PassDesc& desc, const PassResources& res) {
  if (g_pass.commands)
    swdk::fatal("direct: pass begun inside a pass");
  g_pass.cacheObjects = aurora_native_cache(); // RL-NX: A live toggle takes effect at the next pass.
  // RL-NX (Stage125/134): Recycle pre-reserved 2048-entry batch buffer from pool to avoid 368 KiB malloc under __malloc_lock.
  if (g_gxBatch.capacity() < 2048) {
    std::lock_guard<std::mutex> lk(g_gxBatchPoolMutex);
    if (!g_gxBatchPool.empty()) {
      g_gxBatch = std::move(g_gxBatchPool.back());
      g_gxBatchPool.pop_back();
    } else {
      g_gxBatch.reserve(2048);
    }
  }
  g_gxBatch.clear();
  // RL-NX (Stage120/132): Pre-reserve frame owner vectors once to eliminate dlmalloc/AddRef realloc churn.
  if (g_frame.retainedPipeOwners.capacity() < 512) g_frame.retainedPipeOwners.reserve(512);
  if (g_frame.retainedTexOwners.capacity() < 1024) g_frame.retainedTexOwners.reserve(1024);
  if (g_frame.retainedBufOwners.capacity() < 256) g_frame.retainedBufOwners.reserve(256);
  std::shared_ptr<Group> staticGrp, emptyTexGrp;
  {
    Lock l(mutex);
    g_pass.commands = required(encoders, encoder, __func__);
    g_pass.uniforms = group_or_null(res.uniformGroup);
    g_pass.sceneUniforms = group_or_null(res.sceneConstantGroup); // RL-NX:
    g_pass.sceneTransientStorage = group_or_null(res.sceneTransientGroup); // RL-NX (Stage94):
    auto ib = buffers.find(res.indexBuffer);
    g_pass.index = ib == buffers.end() ? nullptr : ib->second;
    staticGrp = group_or_null(res.staticGroup);
    emptyTexGrp = group_or_null(res.emptyTextures);
  }
  g_pass.directTexSets = res.directTexSets;
  g_pass.directTexSetCount = res.directTexSetCount;
  g_pass.target = keep(desc.color);
  std::snprintf(g_pass.label.data(), g_pass.label.size(), "%s", desc.label ? desc.label : "");
  auto depth = desc.depth ? keep(desc.depth) : wgpu::TextureView{};
  const std::array<float, 4> c{desc.clearValue[0], desc.clearValue[1], desc.clearValue[2], desc.clearValue[3]};
  g_pass.commands->emplace_back([view = g_pass.target, depth, c, clear = desc.clearColor,
                                 clearDepth = desc.clearDepth && desc.depth, z = desc.depthClearValue,
                                 s = std::move(staticGrp), e = std::move(emptyTexGrp),
                                 uniforms = g_pass.cacheObjects ? g_pass.uniforms : nullptr,
                                 index = g_pass.cacheObjects ? g_pass.index : nullptr,
                                 cache = g_pass.cacheObjects] {
    begin_pass_native(view, depth, clear, c, clearDepth, z);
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
  // RL-NX (Stage124): Inline viewport into g_gxBatch to avoid mid-pass CommandArena flush & vector realloc.
  auto& slot = g_gxBatch.emplace_back();
  slot.kind = 1;
  slot.vp = DkViewport{x, y, w, h, minDepth, maxDepth};
}

void set_scissor(uint32_t x, uint32_t y, uint32_t w, uint32_t h) {
  // RL-NX (Stage124): Inline scissor into g_gxBatch to avoid mid-pass CommandArena flush & vector realloc.
  auto& slot = g_gxBatch.emplace_back();
  slot.kind = 2;
  slot.sc = DkScissor{x, y, w, h};
}

// Records one GX draw. Objects are looked up once here, under `mutex`; the recorded closure then
// replays without any lookup. A draw whose pipeline or textures were released in the meantime is
// dropped, the same as a draw whose pipeline is still compiling.
bool gx_draw(const GxDraw& d) {
  if (d.immediateBytes > kImmediateBytes)
    swdk::fatal("direct: immediate data %u bytes (limit %u)", d.immediateBytes, kImmediateBytes);
  const std::shared_ptr<Pipeline>* mainPtr = nullptr;
  const std::shared_ptr<Pipeline>* prePtr = nullptr;
  const std::shared_ptr<Group>* texPtr = nullptr;
  // RL-NX (Stage106/133): 1-entry MRU check, then O(1) open-addressed pipeCache/texCache; skip tex lookup on directTexSetId != 0.
  const bool useDirectTex = (d.directTexSetId != 0);
  const bool cached = g_pass.cacheObjects && g_pass.mainPipeline && g_pass.mainHandle == d.main &&
      g_pass.preHandle == d.prepass && (!d.bindTextures || useDirectTex || g_pass.textureHandle == d.textures);
  if (cached) {
    mainPtr = g_pass.mainPipeline;
    prePtr = g_pass.prePipeline;
    if (d.bindTextures && !useDirectTex) texPtr = g_pass.textureGroup;
    ++g_pass.cacheHits;
  } else {
    bool needMain = true, needPre = (d.prepass != nullptr), needTex = (!useDirectTex && d.textures != nullptr);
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
            return false;  // released since Aurora resolved it: skip, as for a pipeline still compiling
          main = it->second;
        }
        if (needPre) {
          auto pit = pipelines.find(d.prepass);
          if (pit == pipelines.end())
            return false;
          pre = pit->second;
        }
        if (needTex && !(tex = group_or_null(d.textures)))
          return false;
      }
      if (needMain) {
        g_frame.dirty = true;
        mainPtr = g_frame.retainedPipes.push_back(std::move(main));
        if (g_pass.cacheObjects) {
          wgpuRenderPipelineAddRef(d.main);
          g_frame.retainedPipeOwners.push_back(wgpu::RenderPipeline::Acquire(d.main));
          pipe_cache_insert(d.main, mainPtr);
        }
      }
      if (needPre) {
        g_frame.dirty = true;
        prePtr = g_frame.retainedPipes.push_back(std::move(pre));
        if (g_pass.cacheObjects) {
          wgpuRenderPipelineAddRef(d.prepass);
          g_frame.retainedPipeOwners.push_back(wgpu::RenderPipeline::Acquire(d.prepass));
          pipe_cache_insert(d.prepass, prePtr);
        }
      }
      if (needTex) {
        g_frame.dirty = true;
        texPtr = g_frame.retainedGroups.push_back(std::move(tex));
        if (g_pass.cacheObjects) {
          wgpuBindGroupAddRef(d.textures);
          g_frame.retainedTexOwners.push_back(wgpu::BindGroup::Acquire(d.textures));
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
        g_frame.dirty = true;
        storagePtr = g_frame.retainedGroups.push_back(std::move(storage));
        if (g_pass.cacheObjects) {
          wgpuBindGroupAddRef(d.storageOverride);
          g_frame.retainedTexOwners.push_back(wgpu::BindGroup::Acquire(d.storageOverride));
          tex_cache_insert(d.storageOverride, storagePtr);
        }
      }
      if (index) {
        g_frame.dirty = true;
        indexPtr = g_frame.retainedBuffers.push_back(std::move(index));
        if (g_pass.cacheObjects) {
          wgpuBufferAddRef(d.indexOverride);
          g_frame.retainedBufOwners.push_back(wgpu::Buffer::Acquire(d.indexOverride));
          buf_cache_insert(d.indexOverride, indexPtr);
        }
      }
    }
  }
  // RL-NX (Stage118/124): Emplace directly into g_gxBatch and copy only immediateBytes (avoids 64B zero-init + double copy).
  auto& slot = g_gxBatch.emplace_back();
  slot.kind = 0;
  auto& cmd = slot.cmd;
  cmd.main = mainPtr;
  cmd.pre = prePtr;
  cmd.tex = texPtr;
  cmd.directTexSetId = d.directTexSetId;
  if (d.immediateBytes)
    std::memcpy(cmd.imm.data(), d.immediates, d.immediateBytes);
  cmd.immBytes = d.immediateBytes;
  cmd.uniformOffset = d.uniformOffset;
  cmd.sceneConstants = d.sceneConstants;
  cmd.constantOffsets = d.constantOffsets;
  if (!d.sceneConstants) cmd.constantOffsets[0] = d.materialOffset;
  cmd.indexOffset = d.indexOffset;
  cmd.vtx = d.vtxCount;
  cmd.idx = d.indexCount;
  cmd.instances = d.instanceCount;
  cmd.bindTextures = d.bindTextures;
  cmd.blend = recordBlend;
  cmd.alpha = d.blendAlpha;
  slot.storage = storagePtr;
  slot.index = indexPtr;
  return true;
}

// RL-NX (Stage173)
void gx_part(uint32_t directTexSetId, uint32_t firstIndex, uint32_t indexCount) {
  auto& slot = g_gxBatch.emplace_back();
  slot.kind = 3;
  slot.cmd.directTexSetId = directTexSetId;
  slot.cmd.vtx = firstIndex;
  slot.cmd.idx = indexCount;
  ++g_pass.gxDraws;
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
  // RL-NX (Stage132): Frame-scoped retainedPipes/Groups/Buffers live in g_frame through wgpuQueueSubmit replay
  // and are recycled once per frame in end_frame(), eliminating per-pass cache teardown & AddRef/Release churn.
  g_pass.commands->emplace_back([target = std::move(g_pass.target), label = g_pass.label,
                                 draws = g_pass.gxDraws, clears = g_pass.clears,
                                 cache = g_pass.cacheObjects, hits = g_pass.cacheHits,
                                 misses = g_pass.cacheMisses, blendSkips = g_pass.blendSkips] { // RL-NX: Replay records cache coverage.
    end_pass_native(target, label.data()); // RL-NX (Stage152)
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
                  label.data()); // RL-NX (Stage152)
      if (cache) {
        swdk::dklog("[native-cache] hits=%llu misses=%llu pass_hits=%llu pass_misses=%llu pass_bindings=%llu blend_skips=%llu",
                    totalHits, totalMisses, (unsigned long long)hits, (unsigned long long)misses,
                    (unsigned long long)(hits + misses), totalBlendSkips); // RL-NX: Draws sharing pass resources.
      }
    }
  });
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
  // RL-NX (Stage134): shared_ptr refcount decrements are atomic; no need to take kd::mutex here.
  g_pass.uniforms.reset();
  g_pass.sceneUniforms.reset();
  g_pass.sceneTransientStorage.reset();
  g_pass.index.reset();
}

void end_frame() {
  if (!g_frame.dirty || g_pass.commands) return;
  g_frame.retainedPipeOwners.clear();
  g_frame.retainedTexOwners.clear();
  g_frame.retainedBufOwners.clear();
  g_frame.pipeCache = {};
  g_frame.texCache = {};
  g_frame.bufCache = {};
  g_frame.retainedPipes.recycle();
  g_frame.retainedGroups.recycle();
  g_frame.retainedBuffers.recycle();
  g_frame.resolvedTexSets.clear();
  g_frame.dirty = false;
}

}  // namespace kd::direct
