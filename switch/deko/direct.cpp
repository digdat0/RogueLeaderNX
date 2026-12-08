// SFA-NX direct renderer, phase 1 step 1: see direct.h. Records into the frame encoder's native
// command list (kd::Commands) in the order Aurora encodes, so passes recorded here and passes
// recorded through the WebGPU entry points interleave correctly within one encoder.
#include "direct.h"

#include "backend_internal.h"

#include <atomic>
#include <bit> // RL-NX: Compare blend constants by their exact float representation.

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
  std::shared_ptr<kd::Pipeline> mainPipeline, prePipeline;
  wgpu::BindGroup textureOwner;
  std::shared_ptr<kd::Group> textureGroup;
  // RL-NX (Stage104): Small pass-local pipeline & texture-group caches eliminate mutex + hash-map misses on alternating materials.
  static constexpr size_t kPipeCacheSize = 16;
  static constexpr size_t kTexCacheSize = 32;
  struct PipeEntry { WGPURenderPipeline handle = nullptr; wgpu::RenderPipeline owner; std::shared_ptr<kd::Pipeline> native; };
  struct TexEntry { WGPUBindGroup handle = nullptr; wgpu::BindGroup owner; std::shared_ptr<kd::Group> native; };
  std::array<PipeEntry, kPipeCacheSize> pipeCache{};
  std::array<TexEntry, kTexCacheSize> texCache{};
  uint32_t pipeCacheCount = 0, pipeCacheNext = 0;
  uint32_t texCacheCount = 0, texCacheNext = 0;
  uint64_t cacheHits = 0, cacheMisses = 0;
  bool blendKnown = false; // RL-NX: Clear draws invalidate the GX zero-RGB blend constant.
  float blendAlpha = 0.f;
  uint64_t blendSkips = 0; // RL-NX: Redundant native blend-constant commands omitted.
} g_pass;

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

// RL-NX: Shared GX replay data leaves the pass's uniform group and index buffer out of each fast capture.
struct GxCommand {
  std::shared_ptr<Pipeline> main, pre;
  std::shared_ptr<Group> tex;
  std::array<uint8_t, kImmediateBytes> imm;
  uint32_t immBytes, uniformOffset;
  bool sceneConstants; // RL-NX: The replay offset count matches its pipeline layout.
  std::array<uint32_t,5> constantOffsets;
  uint64_t indexOffset;
  uint32_t vtx, idx, instances;
  bool bindTextures, blend;
  float alpha;

  void replay() const {
    // Same order and effect as gx::render through the WebGPU entry points.
    std::memcpy(state.immediates.data(), imm.data(), immBytes);
    state.immediatesDirty = true;
    auto& u = state.groups[1];
    u.offsets = {}; // RL-NX: Mixed layouts must not inherit dynamic offsets.
    if (sceneConstants) std::copy(constantOffsets.begin(),constantOffsets.end(),u.offsets.begin());
    else u.offsets[0] = uniformOffset; // RL-NX: Match SetBindGroup and clear other dynamic offsets.
    if (bindTextures) // RL-NX: A null replacement can explicitly clear group 2.
      state.groups[2] = {tex, {}};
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
      state.pipeline = pre;
      issue();
    }
    state.pipeline = main;
    issue();
  }
};

// RL-NX (Stage91): Flat contiguous GX draw batch eliminates per-draw std::function heap
// allocations, indirect calls, and per-draw shared_ptr state save/restore on Core 2.
struct BatchDraw {
  GxCommand cmd;
  std::shared_ptr<Group> storage;
  std::shared_ptr<Buffer> index;
};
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
    const auto priorStorage = state.groups[0].group;
    const auto priorUniforms = state.groups[1].group;
    const auto priorIndex = state.index;
    Group* curStorage = priorStorage.get();
    Group* curUniforms = priorUniforms.get();
    Buffer* curIndex = priorIndex.get();
    bool storageDirty = false, uniformsDirty = false, indexDirty = false;
    for (const auto& e : batch) {
      const auto& c = e.cmd;
      Group* wantUniforms = c.sceneConstants ? sceneUniforms.get() : legacyUniforms.get();
      if (wantUniforms != curUniforms) {
        state.groups[1].group = c.sceneConstants ? sceneUniforms : legacyUniforms;
        curUniforms = wantUniforms;
        uniformsDirty = true;
      }
      // RL-NX (Stage94): Transient scene draws bind sceneTransient (0:0, 0:1, 0:2) so fogRange never faults.
      const auto& targetStorage = e.storage ? e.storage : (c.sceneConstants && sceneTransient ? sceneTransient : priorStorage);
      if (targetStorage.get() != curStorage) {
        state.groups[0].group = targetStorage;
        curStorage = targetStorage.get();
        storageDirty = true;
      }
      Buffer* wantIndex = e.index ? e.index.get() : (cacheObjects ? priorIndex.get() : passIndex.get());
      if (wantIndex != curIndex) {
        state.index = e.index ? e.index : (cacheObjects ? priorIndex : passIndex);
        curIndex = wantIndex;
        indexDirty = true;
      }
      c.replay();
    }
    if (storageDirty) state.groups[0].group = priorStorage;
    if (uniformsDirty) state.groups[1].group = priorUniforms;
    if (indexDirty) state.index = priorIndex;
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
  std::shared_ptr<Pipeline> main, pre;
  std::shared_ptr<Group> tex;
  // RL-NX (Stage104): 1-entry MRU check, then lock-free pass-local pipeCache/texCache before taking kd::mutex.
  const bool cached = g_pass.cacheObjects && g_pass.mainPipeline && g_pass.mainHandle == d.main &&
      g_pass.preHandle == d.prepass && (!d.bindTextures || g_pass.textureOwner.Get() == d.textures);
  if (cached) {
    main = g_pass.mainPipeline;
    pre = g_pass.prePipeline;
    if (d.bindTextures) tex = g_pass.textureGroup;
    ++g_pass.cacheHits;
  } else {
    bool needMain = true, needPre = (d.prepass != nullptr), needTex = (d.textures != nullptr);
    if (g_pass.cacheObjects) {
      if (g_pass.mainPipeline && g_pass.mainHandle == d.main) { main = g_pass.mainPipeline; needMain = false; }
      else {
        for (uint32_t i = 0; i < g_pass.pipeCacheCount; ++i) {
          if (g_pass.pipeCache[i].handle == d.main) { main = g_pass.pipeCache[i].native; needMain = false; break; }
        }
      }
      if (needPre) {
        if (g_pass.prePipeline && g_pass.preHandle == d.prepass) { pre = g_pass.prePipeline; needPre = false; }
        else {
          for (uint32_t i = 0; i < g_pass.pipeCacheCount; ++i) {
            if (g_pass.pipeCache[i].handle == d.prepass) { pre = g_pass.pipeCache[i].native; needPre = false; break; }
          }
        }
      }
      if (needTex) {
        if (g_pass.textureOwner.Get() == d.textures && g_pass.textureGroup) { tex = g_pass.textureGroup; needTex = false; }
        else {
          for (uint32_t i = 0; i < g_pass.texCacheCount; ++i) {
            if (g_pass.texCache[i].handle == d.textures) { tex = g_pass.texCache[i].native; needTex = false; break; }
          }
        }
      }
    }
    if (!needMain && !needPre && !needTex) {
      ++g_pass.cacheHits;
      g_pass.mainHandle = d.main;
      g_pass.preHandle = d.prepass;
      g_pass.mainPipeline = main;
      g_pass.prePipeline = pre;
      if (d.bindTextures) {
        if (d.textures != g_pass.textureOwner.Get()) {
          if (d.textures) wgpuBindGroupAddRef(d.textures);
          g_pass.textureOwner = wgpu::BindGroup::Acquire(d.textures);
        }
        g_pass.textureGroup = tex;
      }
    } else {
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
      if (g_pass.cacheObjects) {
        ++g_pass.cacheMisses;
        auto insertPipe = [&](WGPURenderPipeline h, const std::shared_ptr<kd::Pipeline>& p) {
          const uint32_t idx = g_pass.pipeCacheCount < DirectPass::kPipeCacheSize ? g_pass.pipeCacheCount++ : (g_pass.pipeCacheNext++ % DirectPass::kPipeCacheSize);
          wgpuRenderPipelineAddRef(h);
          g_pass.pipeCache[idx] = {h, wgpu::RenderPipeline::Acquire(h), p};
        };
        if (needMain) insertPipe(d.main, main);
        if (needPre) insertPipe(d.prepass, pre);
        if (needTex) {
          const uint32_t idx = g_pass.texCacheCount < DirectPass::kTexCacheSize ? g_pass.texCacheCount++ : (g_pass.texCacheNext++ % DirectPass::kTexCacheSize);
          wgpuBindGroupAddRef(d.textures);
          g_pass.texCache[idx] = {d.textures, wgpu::BindGroup::Acquire(d.textures), tex};
        }
        g_pass.mainHandle = d.main;
        g_pass.preHandle = d.prepass;
        g_pass.mainPipeline = main;
        g_pass.prePipeline = pre;
        if (d.bindTextures) {
          if (d.textures) wgpuBindGroupAddRef(d.textures);
          g_pass.textureOwner = wgpu::BindGroup::Acquire(d.textures);
          g_pass.textureGroup = tex;
        }
      }
    }
  }
  g_pass.gxDraws += pre ? 2 : 1; // RL-NX: Count recorded draws for replay evidence.
  std::array<uint8_t, kImmediateBytes> imm{};
  if (d.immediateBytes)
    std::memcpy(imm.data(), d.immediates, d.immediateBytes);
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
  // RL-NX: The cached path omits two shared_ptr captures and their reference traffic per GX command.
  GxCommand command{
      .main = std::move(main), .pre = std::move(pre), .tex = std::move(tex), .imm = imm,
      .immBytes = d.immediateBytes, .uniformOffset = d.uniformOffset,
      .sceneConstants = d.sceneConstants, .constantOffsets = d.constantOffsets, .indexOffset = d.indexOffset,
      .vtx = d.vtxCount, .idx = d.indexCount, .instances = d.instanceCount,
      .bindTextures = d.bindTextures, .blend = recordBlend, .alpha = d.blendAlpha,
  };
  std::shared_ptr<Group> storage;
  std::shared_ptr<Buffer> index;
  if (d.sceneConstants && (d.storageOverride || d.indexOverride)) {
    Lock lock(mutex);
    if (d.storageOverride) storage = required(groups, d.storageOverride, __func__);
    if (d.indexOverride) index = required(buffers, d.indexOverride, __func__);
  }
  g_gxBatch.push_back(BatchDraw{std::move(command), std::move(storage), std::move(index)});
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
  // RL-NX: Report bounded cumulative coverage from GPU command replay.
  g_pass.commands->emplace_back([target = std::move(g_pass.target), label = std::move(g_pass.label),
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
  Lock l(mutex);  // the shared_ptrs below are also referenced from maps other threads change
  g_pass = {};
}

}  // namespace kd::direct
