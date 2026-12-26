
#ifdef __SWITCH__
#include "stage145.h"
#endif
#include "recording.hpp"

#include "encoding.hpp"
#include "frame.hpp"
#include "lru_cache.hpp"
#include "resource_cache.hpp"

#include "clear.hpp"
#include "pipeline_cache.hpp"
#include "readback/readback.hpp"
#include "render_worker.hpp"
#include "tex_copy_conv.hpp"
#include "tex_palette_conv.hpp"
#include "texture.hpp"
#include "../gx/fifo.hpp"
#include "../gx/gx.hpp"
#include "../gx/pipeline.hpp"
#include "../gx/native_coordinator.hpp" // RL-NX: Drain before recorder boundaries.
#ifdef AURORA_ENABLE_RMLUI
#include "../rmlui/pipeline.hpp"
#endif
#include "../window.hpp"

#include <array>
#include <cstdlib>
#include <cstring>
#if defined(__aarch64__) || defined(RL_NX_PC_NEON)
#include <arm_neon.h>
#endif
#include <new>
#include <optional>
#include <ranges>
#include <string>
#include <type_traits>
#include <utility>
#include <vector>

#include <magic_enum.hpp>
#include <tracy/Tracy.hpp>

namespace aurora::gfx {
using namespace detail;

namespace {
constexpr Module Log{"aurora::gfx"};
uint32_t g_droppedDraws = 0;  // draws that did not fit this frame's buffers (frame_has_room)

// RL-NX: R2_DEPTH_LOG - one line per pass that a copy ends, naming whether the depth buffer the next pass
// draws into was really cleared. The level builds each frame from two 640x226 display copies (top and bottom
// half in separate EFB passes); a half that keeps stale depth loses its own geometry and the picture flickers.
// This says which half, and whether the depth clear became the pass's own load op or only a clear draw.
bool depth_log_enabled() noexcept {
  static const bool on = std::getenv("R2_DEPTH_LOG") != nullptr;
  return on;
}

struct FrameRecorder {
  FramePacket* packet = nullptr;
  size_t frameSlot = 0;
  uint32_t currentRenderPass = UINT32_MAX;
  uint32_t drawCallCount = 0;
  uint32_t mergedDrawCallCount = 0;
  bool inOffscreen = false;
  std::optional<RenderPass> suspendedEfbPass;
  Viewport suspendedEfbViewport;
  ClipRect suspendedEfbScissor;
  webgpu::TextureWithSampler offscreenColor;
  webgpu::TextureWithSampler offscreenDepth;
  Viewport cachedViewport;
  ClipRect cachedScissor;
  bool suppressRenderWorker = false;
  bool normalRequested = false;
#ifdef AURORA_GFX_DEBUG_GROUPS
  std::vector<std::string> debugGroupStack;
#endif

  [[nodiscard]] bool active() const noexcept { return packet != nullptr; }

  FramePacket& frame() const {
    CHECK(packet != nullptr, "No active recording session");
    return *packet;
  }

  RenderPassList& passes() const { return frame().renderPasses; }
};

FrameRecorder g_recorder;

std::string pass_label(std::string_view kind) {
#ifdef AURORA_GFX_DEBUG_GROUPS
  if (!g_recorder.debugGroupStack.empty()) {
    return fmt::format("{} ({})", kind, g_recorder.debugGroupStack.back());
  }
#endif
  return std::string{kind};
}

void set_efb_targets(RenderPass& pass) {
  const auto& efb = g_recorder.frame().efb;
  const auto& layout = efb.layout;
  pass.colorAttachmentCount = layout.colorAttachmentCount;
  auto& sceneColor = pass.colorAttachments[SceneColorAttachmentIndex];
  sceneColor.semantic = ColorAttachmentSemantic::SceneColor;
  sceneColor.format = layout.colorAttachments[SceneColorAttachmentIndex].format;
  sceneColor.size = efb.color.size;
  sceneColor.view = efb.color.view;
  sceneColor.resolveView = layout.sampleCount > 1 ? efb.resolvedColor.view : nullptr;
  for (uint32_t i = SceneColorAttachmentIndex + 1; i < layout.colorAttachmentCount; ++i) {
    auto& color = pass.colorAttachments[i];
    color.semantic = layout.colorAttachments[i].semantic;
    color.format = layout.colorAttachments[i].format;
    if (color.semantic == ColorAttachmentSemantic::Normal) {
      color.size = efb.normal.size;
      color.view = efb.normal.view;
    } else {
      AURORA_ASSERT(false, "Scene render-target attachment {} has no backing texture", i);
    }
  }
  pass.depthStencilView = efb.depth.view;
  pass.depthStencilFormat = layout.depthStencilFormat;
  pass.copySourceTexture = layout.sampleCount > 1 ? efb.resolvedColor.texture : efb.color.texture;
  pass.copySourceView = layout.sampleCount > 1 ? efb.resolvedColor.view : efb.color.view;
  pass.copySourceDepthView = efb.depth.view;
  if (efb.normal.texture) {
    pass.copySourceNormalTexture = efb.normal.texture;
  }
  pass.msaaSamples = layout.sampleCount;
  pass.hasDepth = true;
  pass.hasStencil = false;
  pass.targetLayoutValid = false; // RL-NX (Stage122)
}

void set_single_color_target(RenderPass& pass, wgpu::TextureFormat format, const wgpu::Extent3D size,
                             wgpu::TextureView view, wgpu::TextureView resolveView = {}) {
  auto& color = pass.colorAttachments[SceneColorAttachmentIndex];
  color.semantic = ColorAttachmentSemantic::SceneColor;
  color.format = format;
  color.size = size;
  color.view = std::move(view);
  color.resolveView = std::move(resolveView);
  pass.colorAttachmentCount = 1;
  pass.targetLayoutValid = false; // RL-NX (Stage122)
}

struct OffscreenCacheKey {
  uint32_t width;
  uint32_t height;
  wgpu::TextureFormat colorFormat;
  wgpu::TextureFormat depthFormat;

  bool operator==(const OffscreenCacheKey&) const = default;
  template <typename H>
  friend H AbslHashValue(H h, const OffscreenCacheKey& key) {
    return H::combine(std::move(h), key.width, key.height, key.colorFormat, key.depthFormat);
  }
};
struct OffscreenCacheEntry {
  webgpu::TextureWithSampler color;
  webgpu::TextureWithSampler depth;

  uint64_t size_bytes() const {
    return calc_texture_size(color.format, color.size.width, color.size.height, 1) +
           calc_texture_size(depth.format, depth.size.width, depth.size.height, 1);
  }
};
LruCache<OffscreenCacheKey, OffscreenCacheEntry> g_offscreenCache{RenderTextureCacheLimits};

// Pooled destinations for the public resolve_pass API. Entries are recycled
// per frame slot: a slot is only re-acquired after the render worker has
// submitted its previous frame, and queue serialization orders the new frame's
// copies after the old frame's reads.
struct PassSnapshotEntry {
  webgpu::TextureWithSampler color;
  webgpu::TextureWithSampler depth; // R32Float raw depth
  webgpu::TextureWithSampler normal;
};
struct PassSnapshotPool {
  std::vector<PassSnapshotEntry> entries;
  size_t used = 0;
};
std::array<PassSnapshotPool, FrameSlotCount> g_passSnapshotPools;

PassSnapshotEntry& acquire_pass_snapshot(uint32_t width, uint32_t height, bool wantColor, bool wantDepth,
                                         bool wantNormal) {
  auto& pool = g_passSnapshotPools[g_recorder.frameSlot];
#ifdef AURORA_GFX_DEKO3D
  // RL-NX (Stage171): one colour snapshot per frame slot. The only user (gx_bridge.cpp seamBlend, wide menus) samples it
  // in the very next draw, and the copies are ordered with full barriers on both sides, so the next snapshot may
  // overwrite it. A menu frame takes about 20: at 1280x720 the pool held 157 MiB until the game closed.
  if (wantColor && !wantDepth && !wantNormal) {
    pool.used = 0;
  }
#endif
  if (pool.used == pool.entries.size()) {
    pool.entries.emplace_back();
  }
  auto& entry = pool.entries[pool.used++];
  const wgpu::Extent3D size{width, height, 1};
  if (wantColor && (!entry.color.texture || entry.color.size.width != width || entry.color.size.height != height ||
                    entry.color.format != webgpu::g_efbFormat)) {
    const auto format = webgpu::g_efbFormat;
    const wgpu::TextureDescriptor desc{
        .label = "Pass Snapshot Color",
        .usage = wgpu::TextureUsage::CopyDst | wgpu::TextureUsage::TextureBinding | wgpu::TextureUsage::CopySrc,
        .dimension = wgpu::TextureDimension::e2D,
        .size = size,
        .format = format,
        .mipLevelCount = 1,
        .sampleCount = 1,
    };
    auto texture = webgpu::g_device.CreateTexture(&desc);
    auto view = texture.CreateView();
    entry.color = webgpu::TextureWithSampler{
        .texture = std::move(texture),
        .view = std::move(view),
        .size = size,
        .format = format,
    };
  }
  if (wantDepth && (!entry.depth.texture || entry.depth.size.width != width || entry.depth.size.height != height)) {
    const wgpu::TextureDescriptor desc{
        .label = "Pass Snapshot Depth",
        .usage =
            wgpu::TextureUsage::RenderAttachment | wgpu::TextureUsage::TextureBinding | wgpu::TextureUsage::CopySrc,
        .dimension = wgpu::TextureDimension::e2D,
        .size = size,
        .format = wgpu::TextureFormat::R32Float,
        .mipLevelCount = 1,
        .sampleCount = 1,
    };
    auto texture = webgpu::g_device.CreateTexture(&desc);
    auto view = texture.CreateView();
    entry.depth = webgpu::TextureWithSampler{
        .texture = std::move(texture),
        .view = std::move(view),
        .size = size,
        .format = wgpu::TextureFormat::R32Float,
    };
  }
  if (wantNormal && (!entry.normal.texture || entry.normal.size.width != width || entry.normal.size.height != height)) {
    const wgpu::TextureDescriptor desc{
        .label = "Pass Snapshot Normal",
        .usage = wgpu::TextureUsage::CopyDst | wgpu::TextureUsage::TextureBinding | wgpu::TextureUsage::CopySrc,
        .dimension = wgpu::TextureDimension::e2D,
        .size = size,
        .format = webgpu::NormalBufferFormat,
        .mipLevelCount = 1,
        .sampleCount = 1,
    };
    auto texture = webgpu::g_device.CreateTexture(&desc);
    auto view = texture.CreateView();
    entry.normal = webgpu::TextureWithSampler{
        .texture = std::move(texture),
        .view = std::move(view),
        .size = size,
        .format = webgpu::NormalBufferFormat,
    };
  }
  return entry;
}

FramePacket& current_frame_packet() { return g_recorder.frame(); }

RenderPassList& current_render_passes() { return g_recorder.passes(); }

StagingHighWater current_high_water(const FramePacket& frame) noexcept {
  return {
      .verts = static_cast<uint32_t>(frame.verts.size()),
      .uniforms = static_cast<uint32_t>(frame.uniforms.size()),
      .indices = static_cast<uint32_t>(frame.indices.size()),
      .storage = static_cast<uint32_t>(frame.storage.size()),
      .textureUpload = static_cast<uint32_t>(frame.textureUpload.size()),
      .textureUploadCount = frame.textureUploads.size(),
  };
}

// RL-NX (Stage173): how much of the frame's storage buffer the operations recorded so far copy to the GPU. A byte below this is
// final: writing it later would not reach the GPU.
static struct { uint64_t frame = UINT64_MAX; uint32_t end = 0; } sStorageCaptured;
FrameOp capture_frame_op(FramePacket& frame, FrameOpType type, uint32_t index) {
  FrameOp op{
      .type = type,
      .index = index,
      .renderPass =
          type == FrameOpType::RenderPass && index < frame.renderPasses.size() ? &frame.renderPasses[index] : nullptr,
      .textureCopy = type == FrameOpType::TextureCopy && index < frame.textureCopies.size()
                         ? &frame.textureCopies[index]
                         : nullptr,
      .encoderTask =
          type == FrameOpType::EncoderTask && index < frame.encoderTasks.size() ? &frame.encoderTasks[index] : nullptr,
      .readbackTask =
          type == FrameOpType::Readback && index < frame.readbackTasks.size() ? &frame.readbackTasks[index] : nullptr,
      .resampleTask =
          type == FrameOpType::Resample && index < frame.resampleTasks.size() ? &frame.resampleTasks[index] : nullptr,
      .highWater = current_high_water(frame),
  };
  sStorageCaptured = {frame.frameId, op.highWater.storage}; // RL-NX (Stage173)
  op.textureUploads.reserve(op.highWater.textureUploadCount);
  for (size_t i = 0; i < op.highWater.textureUploadCount; ++i) {
    op.textureUploads.push_back(&frame.textureUploads[i]);
  }
  return op;
}

void seal_pass(FramePacket& frame, uint32_t passIndex) {
  if (passIndex >= frame.renderPasses.size()) {
    return;
  }
  auto& pass = frame.renderPasses[passIndex];
  if (pass.sealed) {
    return;
  }
  pass.sealed = true;
}

#if defined(__SWITCH__) && (defined(__aarch64__) || defined(RL_NX_PC_NEON))
// RL-NX (Stage172): uploads over 256 B (model arrays, about 2.4 MB a frame in Hoth) read memory the core has not cached and
// write uncached staging memory. Reading a few lines ahead hides the misses that a short array gives the hardware
// prefetcher no time to learn. With PERF LOG on, memcpy and this copy take turns by frame and are timed ([pm-172]).
static uint64_t sCopies172[2][3]{}; // [memcpy, prefetching][calls, bytes, ticks]
static void prefetching_copy(uint8_t* dst, const uint8_t* src, size_t n) noexcept { // n >= 64
  constexpr size_t kAhead = 384;
  for (size_t p = 0; p < kAhead && p < n; p += 64) __builtin_prefetch(src + p, 0, 0);
  size_t off = 0;
  for (; off + 64 <= n; off += 64) {
    if (off + kAhead < n) __builtin_prefetch(src + off + kAhead, 0, 0);
    const uint8x16_t a = vld1q_u8(src + off), b = vld1q_u8(src + off + 16), c = vld1q_u8(src + off + 32),
                     d = vld1q_u8(src + off + 48);
    vst1q_u8(dst + off, a);
    vst1q_u8(dst + off + 16, b);
    vst1q_u8(dst + off + 32, c);
    vst1q_u8(dst + off + 48, d);
  }
  if (off < n) {
    const size_t t = n - 64;
    const uint8x16_t a = vld1q_u8(src + t), b = vld1q_u8(src + t + 16), c = vld1q_u8(src + t + 32), d = vld1q_u8(src + t + 48);
    vst1q_u8(dst + t, a);
    vst1q_u8(dst + t + 16, b);
    vst1q_u8(dst + t + 32, c);
    vst1q_u8(dst + t + 48, d);
  }
}
static void upload_copy(uint8_t* dst, const uint8_t* src, size_t n) noexcept {
  if (!s145::enabled.load(std::memory_order_relaxed)) [[likely]] {
    prefetching_copy(dst, src, n);
    return;
  }
  const unsigned which = current_frame() & 1u;
  const uint64_t t0 = s136::tick();
  if (which) prefetching_copy(dst, src, n);
  else memcpy(dst, src, n);
  sCopies172[which][0]++;
  sCopies172[which][1] += n;
  sCopies172[which][2] += s136::tick() - t0;
}
#endif
Range push(ByteBuffer& target, const uint8_t* data, size_t length, size_t alignment) {
  // RL-NX (Stage124/126): Single-check fast path for non-owned mapped GPU frame buffers (reverted push_copy_fast; libc memcpy is faster on A57).
  if (!target.owned()) [[likely]] {
    const size_t begin = target.size();
    const size_t alignedBegin = alignment != 0 ? AURORA_ALIGN(begin, alignment) : begin;
    if (alignedBegin + length > target.capacity()) [[unlikely]] {
      auto& f = current_frame_packet();
      Log.fatal("frame buffer overflow pushing {} bytes: verts {}/{} indices {}/{} uniforms {}/{} storage {}/{}", length,
                f.verts.size(), f.verts.capacity(), f.indices.size(), f.indices.capacity(), f.uniforms.size(),
                f.uniforms.capacity(), f.storage.size(), f.storage.capacity());
    }
    if (length > 0) {
      // RL-NX (Stage158/162): Inline copies up to 256B with AArch64 NEON to bypass PLT memmove
      // (covers header224, pool_index rows, and small vertex/uniform pushes).
      uint8_t* dst = target.data() + alignedBegin;
#if defined(__aarch64__) || defined(RL_NX_PC_NEON)
      if (length <= 256) {
        if (length >= 64) {
          size_t off = 0;
          while (off + 64 <= length) {
            uint8x16_t v0 = vld1q_u8(data + off);
            uint8x16_t v1 = vld1q_u8(data + off + 16);
            uint8x16_t v2 = vld1q_u8(data + off + 32);
            uint8x16_t v3 = vld1q_u8(data + off + 48);
            vst1q_u8(dst + off, v0);
            vst1q_u8(dst + off + 16, v1);
            vst1q_u8(dst + off + 32, v2);
            vst1q_u8(dst + off + 48, v3);
            off += 64;
          }
          if (off < length) {
            const size_t tail = length - 64;
            uint8x16_t v0 = vld1q_u8(data + tail);
            uint8x16_t v1 = vld1q_u8(data + tail + 16);
            uint8x16_t v2 = vld1q_u8(data + tail + 32);
            uint8x16_t v3 = vld1q_u8(data + tail + 48);
            vst1q_u8(dst + tail, v0);
            vst1q_u8(dst + tail + 16, v1);
            vst1q_u8(dst + tail + 32, v2);
            vst1q_u8(dst + tail + 48, v3);
          }
        } else if (length >= 32) {
          uint8x16_t v0 = vld1q_u8(data);
          uint8x16_t v1 = vld1q_u8(data + 16);
          uint8x16_t v2 = vld1q_u8(data + length - 32);
          uint8x16_t v3 = vld1q_u8(data + length - 16);
          vst1q_u8(dst, v0);
          vst1q_u8(dst + 16, v1);
          vst1q_u8(dst + length - 32, v2);
          vst1q_u8(dst + length - 16, v3);
        } else if (length >= 16) {
          uint8x16_t v0 = vld1q_u8(data);
          uint8x16_t v1 = vld1q_u8(data + length - 16);
          vst1q_u8(dst, v0);
          vst1q_u8(dst + length - 16, v1);
        } else if (length >= 8) {
          memcpy(dst, data, 8);
          memcpy(dst + length - 8, data + length - 8, 8);
        } else if (length >= 4) {
          memcpy(dst, data, 4);
          memcpy(dst + length - 4, data + length - 4, 4);
        } else {
          dst[0] = data[0];
          if (length >= 2) dst[1] = data[1];
          if (length == 3) dst[2] = data[2];
        }
      } else {
        upload_copy(dst, data, length); // RL-NX (Stage172)
      }
#else
      if (length <= 64) {
        if (length >= 32) {
          memcpy(dst, data, 32);
          memcpy(dst + length - 32, data + length - 32, 32);
        } else if (length >= 16) {
          memcpy(dst, data, 16);
          memcpy(dst + length - 16, data + length - 16, 16);
        } else if (length >= 8) {
          memcpy(dst, data, 8);
          memcpy(dst + length - 8, data + length - 8, 8);
        } else if (length >= 4) {
          memcpy(dst, data, 4);
          memcpy(dst + length - 4, data + length - 4, 4);
        } else {
          dst[0] = data[0];
          if (length >= 2) dst[1] = data[1];
          if (length == 3) dst[2] = data[2];
        }
      } else {
        memcpy(dst, data, length);
      }
#endif
    }
    target.commit_written((alignedBegin - begin) + length);
    return {static_cast<uint32_t>(alignedBegin), static_cast<uint32_t>(length)};
  }
  if (alignment != 0) {
    const size_t begin = target.size();
    const size_t alignedBegin = AURORA_ALIGN(begin, alignment);
    if (alignedBegin > begin) {
      target.append_zeroes(alignedBegin - begin);
    }
  }
  const auto begin = target.size();
  if (length > 0) {
    target.append(data, length);
  }
  return {static_cast<uint32_t>(begin), static_cast<uint32_t>(length)};
}

Range map(ByteBuffer& target, size_t length, size_t alignment) {
  if (alignment != 0) {
    const size_t begin = target.size();
    const size_t alignedBegin = AURORA_ALIGN(begin, alignment);
    if (alignedBegin > begin) {
      target.append_zeroes(alignedBegin - begin);
    }
  }
  auto begin = target.size();
  if (length > 0) {
    target.append_zeroes(length);
  }
  return {static_cast<uint32_t>(begin), static_cast<uint32_t>(length)};
}

// For our public API, warn instead of fatal-ing when called outside an active recording frame.
bool check_recording(const char* name) {
  if (!g_recorder.active())
    UNLIKELY {
      Log.warn("{}: called outside an active frame", name);
      return false;
    }
  return true;
}

void push_command(CommandType type, const Command::Data& data) {
  gx::scene::native_scene_barrier(); // RL-NX: Preserve pending native/legacy order.
  if (g_recorder.currentRenderPass == UINT32_MAX)
    UNLIKELY {
      Log.warn("Dropping command {}", magic_enum::enum_name(type));
      return;
    }
  auto& renderPass = current_render_passes()[g_recorder.currentRenderPass];
  AURORA_ASSERT(!renderPass.sealed, "Attempted to append command {} to sealed render pass {}",
                magic_enum::enum_name(type), g_recorder.currentRenderPass);
  if (type == CommandType::Draw || type == CommandType::CustomDraw) {
    renderPass.hasDraws = true;
  }
  renderPass.commands.push_back({
      .type = type,
#ifdef AURORA_GFX_DEBUG_GROUPS
      .debugGroupStack = g_recorder.debugGroupStack,
#endif
      .data = data,
  });
}

template <class T>
concept InlinePayload =
    std::is_trivially_copyable_v<T> && std::is_aggregate_v<T> && std::is_trivially_destructible_v<T>;

template <InlinePayload T>
T& inline_payload(void* ptr) noexcept {
  // C++20 equivalent of C++23's std::start_lifetime_as
  return *std::launder(static_cast<T*>(std::memmove(ptr, ptr, sizeof(T))));
}

template <auto Renderer, InlinePayload T>
void encode_draw(void* payload, const wgpu::RenderPassEncoder& pass, const RenderPass& passInfo) {
  const T& data = inline_payload<T>(payload);
  if constexpr (std::is_invocable_v<decltype(Renderer), const T&, const wgpu::RenderPassEncoder&,
                                    const wgpu::Extent3D&>) {
    Renderer(data, pass, passInfo.colorAttachments[SceneColorAttachmentIndex].size);
  } else {
    static_assert(std::is_invocable_v<decltype(Renderer), const T&, const wgpu::RenderPassEncoder&>);
    Renderer(data, pass);
  }
}

template <auto Renderer, InlinePayload T>
DrawCommand make_draw_command(const T& data) {
  static_assert(sizeof(T) <= InlineDrawPayloadSize);
  static_assert(alignof(T) <= alignof(std::max_align_t));
  DrawCommand command{.encoder = encode_draw<Renderer, T>};
  std::memcpy(command.payload.data(), &data, sizeof(data));
  return command;
}

void push_draw_command(DrawCommand data) {
  push_command(CommandType::Draw, Command::Data{.draw = data});
  ++g_recorder.drawCallCount;
}

// RL-NX (Stage127): Emplace draw command directly into renderPass.commands with a single sizeof(T) memcpy
// (eliminates 6 redundant struct copies & memmove per draw in push_draw_command -> push_command).
template <auto Renderer, InlinePayload T>
void push_draw_command_direct(const T& data) {
  static_assert(sizeof(T) <= InlineDrawPayloadSize);
  static_assert(alignof(T) <= alignof(std::max_align_t));
  gx::scene::native_scene_barrier();
  if (g_recorder.currentRenderPass == UINT32_MAX)
    UNLIKELY {
      Log.warn("Dropping command Draw");
      return;
    }
  auto& renderPass = current_render_passes()[g_recorder.currentRenderPass];
  AURORA_ASSERT(!renderPass.sealed, "Attempted to append command Draw to sealed render pass {}",
                g_recorder.currentRenderPass);
  renderPass.hasDraws = true;
  auto& cmd = renderPass.commands.emplace_back(Command{
      .type = CommandType::Draw,
#ifdef AURORA_GFX_DEBUG_GROUPS
      .debugGroupStack = g_recorder.debugGroupStack,
#endif
      .data = {.debugMarkerIndex = 0},
  });
  cmd.data.draw.encoder = encode_draw<Renderer, T>;
  std::memcpy(cmd.data.draw.payload.data(), &data, sizeof(data));
  ++g_recorder.drawCallCount;
}

OffscreenCacheEntry get_offscreen_textures(uint32_t width, uint32_t height) {
  const auto colorFormat = webgpu::g_efbFormat;
  const auto depthFormat = webgpu::g_graphicsConfig.depthFormat;
  const OffscreenCacheKey key{width, height, colorFormat, depthFormat};
  if (const auto* entry = g_offscreenCache.find(key)) {
    return *entry;
  }
  const wgpu::Extent3D size{width, height, 1};
  const wgpu::TextureDescriptor colorDesc{
      .label = "Offscreen Color",
      .usage = wgpu::TextureUsage::RenderAttachment | wgpu::TextureUsage::TextureBinding | wgpu::TextureUsage::CopySrc |
               wgpu::TextureUsage::CopyDst,
      .dimension = wgpu::TextureDimension::e2D,
      .size = size,
      .format = colorFormat,
      .mipLevelCount = 1,
      .sampleCount = 1,
  };
  auto colorTexture = webgpu::g_device.CreateTexture(&colorDesc);
  auto colorView = colorTexture.CreateView();
  webgpu::TextureWithSampler color{
      .texture = std::move(colorTexture),
      .view = std::move(colorView),
      .size = size,
      .format = colorFormat,
  };
  const wgpu::TextureDescriptor depthDesc{
      .label = "Offscreen Depth",
      .usage = wgpu::TextureUsage::RenderAttachment | wgpu::TextureUsage::TextureBinding,
      .dimension = wgpu::TextureDimension::e2D,
      .size = size,
      .format = depthFormat,
      .mipLevelCount = 1,
      .sampleCount = 1,
  };
  auto depthTexture = webgpu::g_device.CreateTexture(&depthDesc);
  auto depthView = depthTexture.CreateView();
  webgpu::TextureWithSampler depth{
      .texture = std::move(depthTexture),
      .view = std::move(depthView),
      .size = size,
      .format = depthFormat,
  };
  OffscreenCacheEntry entry{
      .color = std::move(color),
      .depth = std::move(depth),
  };
  g_offscreenCache.insert(key, entry, entry.size_bytes());
  return entry;
}

void enqueue_pass(FramePacket& frame, uint32_t passIndex);

void resume_pass_loading(const RenderPass& prevPass) {
  RenderPass newPass{
      .label = pass_label(g_recorder.inOffscreen ? "Offscreen" : "EFB"),
      .colorAttachments = prevPass.colorAttachments,
      .colorAttachmentCount = prevPass.colorAttachmentCount,
      .depthStencilView = prevPass.depthStencilView,
      .depthStencilFormat = prevPass.depthStencilFormat,
      .copySourceTexture = prevPass.copySourceTexture,
      .copySourceView = prevPass.copySourceView,
      .copySourceDepthView = prevPass.copySourceDepthView,
      .copySourceNormalTexture = prevPass.copySourceNormalTexture,
      .msaaSamples = prevPass.msaaSamples,
      .clearDepth = false,
      .hasDepth = prevPass.hasDepth,
      .hasStencil = prevPass.hasStencil,
  };
  for (uint32_t i = 0; i < newPass.colorAttachmentCount; ++i) {
    newPass.colorAttachments[i].loadOp = wgpu::LoadOp::Undefined;
    newPass.colorAttachments[i].clear = false;
  }
  newPass.commands.reserve(8192);  // RL-NX (Stage127): Prevent mid-frame reallocation/memmove on 4300+ draw Hoth passes.
  current_render_passes().emplace_back(std::move(newPass));
  ++g_recorder.currentRenderPass;
  push_command(CommandType::SetViewport, Command::Data{.setViewport = g_recorder.cachedViewport});
  push_command(CommandType::SetScissor, Command::Data{.setScissor = g_recorder.cachedScissor});
}

void suspend_efb() {
  AURORA_ASSERT(g_recorder.active() && g_recorder.currentRenderPass != UINT32_MAX,
                "suspend_efb called outside of an active recording frame");
  AURORA_ASSERT(!g_recorder.inOffscreen, "suspend_efb called while offscreen rendering is active");
  AURORA_ASSERT(!g_recorder.suspendedEfbPass, "suspend_efb called with an EFB pass already suspended");

  auto& currentPass = current_render_passes()[g_recorder.currentRenderPass];
  if (!currentPass.has_consumer()) {
    g_recorder.suspendedEfbPass = std::move(currentPass);
    current_render_passes().pop_back();
    --g_recorder.currentRenderPass;
  } else {
    enqueue_pass(current_frame_packet(), g_recorder.currentRenderPass);
  }
  g_recorder.suspendedEfbViewport = g_recorder.cachedViewport;
  g_recorder.suspendedEfbScissor = g_recorder.cachedScissor;
}

void finish_current_offscreen() {
  AURORA_ASSERT(g_recorder.active() && g_recorder.currentRenderPass != UINT32_MAX,
                "finish_current_offscreen called outside of an active recording frame");
  AURORA_ASSERT(g_recorder.inOffscreen, "finish_current_offscreen called without an active offscreen pass");

  auto& offscreenPass = current_render_passes()[g_recorder.currentRenderPass];
  offscreenPass.discardable = !offscreenPass.has_consumer();
  enqueue_pass(current_frame_packet(), g_recorder.currentRenderPass);
  g_recorder.offscreenColor = {};
  g_recorder.offscreenDepth = {};
}

void start_offscreen(uint32_t width, uint32_t height) {
  AURORA_ASSERT(width != 0 && height != 0, "start_offscreen requires nonzero dimensions ({}x{})", width, height);
  AURORA_ASSERT(g_recorder.active(), "start_offscreen called outside of an active recording frame");

  auto offscreenEntry = get_offscreen_textures(width, height);
  g_recorder.offscreenColor = std::move(offscreenEntry.color);
  g_recorder.offscreenDepth = std::move(offscreenEntry.depth);

  RenderPass newPass{
      .label = pass_label("Offscreen"),
      .depthStencilView = g_recorder.offscreenDepth.view,
      .depthStencilFormat = g_recorder.offscreenDepth.format,
      .copySourceTexture = g_recorder.offscreenColor.texture,
      .copySourceView = g_recorder.offscreenColor.view,
      .copySourceDepthView = g_recorder.offscreenDepth.view,
      .msaaSamples = 1,
      .clearDepthValue = gx::UseReversedZ ? 0.f : 1.f,
      .clearDepth = true,
      .hasDepth = true,
      .hasStencil = false,
  };
  set_single_color_target(newPass, g_recorder.offscreenColor.format, {width, height}, g_recorder.offscreenColor.view);
  current_render_passes().emplace_back(std::move(newPass));
  ++g_recorder.currentRenderPass;
  g_recorder.inOffscreen = true;

  g_recorder.cachedViewport = {0.f, 0.f, static_cast<float>(width), static_cast<float>(height), 0.f, 1.f};
  g_recorder.cachedScissor = {0, 0, static_cast<int32_t>(width), static_cast<int32_t>(height)};
  push_command(CommandType::SetViewport, Command::Data{.setViewport = g_recorder.cachedViewport});
  push_command(CommandType::SetScissor, Command::Data{.setScissor = g_recorder.cachedScissor});
}

void restore_efb() {
  AURORA_ASSERT(g_recorder.active(), "restore_efb called outside of an active recording frame");
  AURORA_ASSERT(g_recorder.inOffscreen, "restore_efb called without a suspended EFB pass");

  g_recorder.inOffscreen = false;
  if (g_recorder.suspendedEfbPass) {
    current_render_passes().emplace_back(std::move(*g_recorder.suspendedEfbPass));
    g_recorder.suspendedEfbPass.reset();
  } else {
    auto& pass = current_render_passes().emplace_back();
    pass.label = pass_label("EFB");
    set_efb_targets(pass);
    for (uint32_t i = 0; i < pass.colorAttachmentCount; ++i) {
      pass.colorAttachments[i].clear = false;
      pass.colorAttachments[i].loadOp = wgpu::LoadOp::Undefined;
    }
    pass.clearDepth = false;
  }
  ++g_recorder.currentRenderPass;
  set_efb_targets(current_render_passes()[g_recorder.currentRenderPass]);

  g_recorder.cachedViewport = g_recorder.suspendedEfbViewport;
  g_recorder.cachedScissor = g_recorder.suspendedEfbScissor;
  push_command(CommandType::SetViewport, Command::Data{.setViewport = g_recorder.cachedViewport});
  push_command(CommandType::SetScissor, Command::Data{.setScissor = g_recorder.cachedScissor});
}

void enqueue_op(FramePacket& frame, uint32_t opIndex) {
  if (opIndex >= frame.ops.size() || g_recorder.suppressRenderWorker) {
    return;
  }
  auto op = frame.ops[opIndex];
  render_worker::enqueue_encode_pass(frame.frameId, opIndex, [packet = &frame, op = std::move(op)] {
    if (op.renderPass == nullptr && op.textureCopy == nullptr && op.encoderTask == nullptr &&
        op.readbackTask == nullptr && op.resampleTask == nullptr) {
      return;
    }
    encode_op(packet->encoder, *packet, op);
  });
}

void enqueue_pass(FramePacket& frame, uint32_t passIndex) {
  gx::scene::native_scene_barrier(); // RL-NX: Preserve pending native/legacy order.
  seal_pass(frame, passIndex);
  const auto opIndex = static_cast<uint32_t>(frame.ops.size());
  frame.ops.emplace_back(capture_frame_op(frame, FrameOpType::RenderPass, passIndex));
  enqueue_op(frame, opIndex);
}

struct PresentPool {
  std::vector<webgpu::TextureWithSampler> textures;
  size_t used = 0;
};
std::array<PresentPool, FrameSlotCount> g_presentPools;

webgpu::TextureWithSampler g_xfb;
// RL-NX (Stage173): the finished picture without a copy. A display copy of (nearly) the whole frame that also clears it hands
// the frame's image over as the XFB, and drawing goes on in the other image of a pair. With one sample per pixel the
// "resolved" image is unused and has the same size and format, so it is the second one. g_xfbRect: the picture inside g_xfb.
struct EfbSwap {
  WGPUTexture first = nullptr; // the frame buffer the pair was made for; another one (new resolution) starts over
  bool swapped = false;        // drawing goes to the resolved image
};
EfbSwap g_efbSwap;
ClipRect g_xfbRect{};
bool g_xfbIsEfb = false;
webgpu::TextureWithSampler g_xfbCopy; // the image acquire_xfb copies into, kept while g_xfb is an EFB image

bool efb_swap_enabled() {
#ifdef AURORA_GFX_DEKO3D
  static const bool on = [] { const char* e = getenv("R2_EFB_SWAP"); return !(e && *e == '0'); }();
  return on;
#else
  return false; // the desktop presents resample the whole image
#endif
}

const webgpu::TextureWithSampler& acquire_xfb(uint32_t width, uint32_t height, wgpu::TextureFormat format) {
  if (g_xfbIsEfb) { // RL-NX (Stage173)
    g_xfb = std::move(g_xfbCopy);
    g_xfbCopy = {};
    g_xfbIsEfb = false;
  }
  g_xfbRect = {0, 0, static_cast<int32_t>(width), static_cast<int32_t>(height)};
  if (!g_xfb.texture || g_xfb.size.width != width || g_xfb.size.height != height || g_xfb.format != format) {
    const wgpu::Extent3D size{width, height, 1};
    const wgpu::TextureDescriptor desc{
        .label = "XFB",
        .usage = wgpu::TextureUsage::CopyDst | wgpu::TextureUsage::TextureBinding | wgpu::TextureUsage::CopySrc,
        .dimension = wgpu::TextureDimension::e2D,
        .size = size,
        .format = format,
        .mipLevelCount = 1,
        .sampleCount = 1,
    };
    auto texture = webgpu::g_device.CreateTexture(&desc);
    auto view = texture.CreateView();
    g_xfb = webgpu::TextureWithSampler{
        .texture = std::move(texture),
        .view = std::move(view),
        .size = size,
        .format = format,
    };
  }
  return g_xfb;
}

present::Request record_present(present::TargetSnapshot target, webgpu::TextureWithSampler source,
                                bool resample = true, float contentScaleY = 1.f) {
  auto& frame = current_frame_packet();
  // contentScaleY: present the source this much taller than its pixels (letterbox fill)
  const auto contentHeight =
      std::max(1u, static_cast<uint32_t>(std::lround(static_cast<double>(source.size.height) * contentScaleY)));
  const auto viewport = webgpu::calculate_present_viewport(target.size.native_fb_width, target.size.native_fb_height,
                                                           source.size.width, contentHeight);
  if (!resample) {
    return {
        .target = std::move(target),
        .source = std::move(source),
        .viewport = viewport,
    };
  }

  const auto width = std::max(1u, static_cast<uint32_t>(std::lround(viewport.width)));
  const auto height = std::max(1u, static_cast<uint32_t>(std::lround(viewport.height)));
  auto& pool = g_presentPools[g_recorder.frameSlot];
  if (pool.used == pool.textures.size()) {
    pool.textures.emplace_back();
  }

  auto& destination = pool.textures[pool.used++];
  if (!destination.view || destination.size.width != width || destination.size.height != height ||
      destination.format != color_format()) {
    destination = webgpu::create_render_texture(width, height, false);
  }

  // Offscreen render targets do not need their own sampler until presented.
  if (!source.sampler) {
    source.sampler = destination.sampler;
  }

  const auto uniform = push_uniform(webgpu::resample_uniform(width, height));
  const auto taskIndex = static_cast<uint32_t>(frame.resampleTasks.size());
  frame.resampleTasks.push_back({
      .source = std::move(source),
      .destination = destination,
      .uniformRange = uniform,
  });
  const auto opIndex = static_cast<uint32_t>(frame.ops.size());
  frame.ops.emplace_back(capture_frame_op(frame, FrameOpType::Resample, taskIndex));
  enqueue_op(frame, opIndex);

  return {
      .target = std::move(target),
      .source = destination,
      .viewport = viewport,
  };
}
} // namespace

namespace detail {

void prepare_recording() {
  if (g_recorder.normalRequested && webgpu::enable_normal_buffer()) {
    g_recorder.normalRequested = false;
  }
}

void begin_recording(FramePacket& packet, size_t frameSlot) {
  CHECK(!g_recorder.active(), "A recording session is already active");
  if (!packet.efb.layout.colorAttachmentCount) {
    prepare_recording();
    packet.efb = efb::capture_state();
  }
  // RL-NX (Stage173): the packet was given the frame buffer pair in its original order
  if (packet.efb.color.texture.Get() != g_efbSwap.first) {
    g_efbSwap = {.first = packet.efb.color.texture.Get()};
  } else if (g_efbSwap.swapped) {
    std::swap(packet.efb.color, packet.efb.resolvedColor);
  }
  g_recorder.packet = &packet;
  g_recorder.frameSlot = frameSlot;
  g_passSnapshotPools[frameSlot].used = 0;
  g_presentPools[frameSlot].used = 0;
  g_recorder.drawCallCount = 0;
  g_recorder.mergedDrawCallCount = 0;
  g_recorder.suspendedEfbPass.reset();

  current_render_passes().emplace_back();
  auto& pass = current_render_passes()[0];
  pass.label = pass_label("EFB");
  set_efb_targets(pass);
  pass.colorAttachments[SceneColorAttachmentIndex].clearValue = gx::g_gxState.clearColor;
  pass.clearDepthValue = gx::clear_depth_value();
  g_recorder.currentRenderPass = 0;
  g_recorder.cachedViewport = gx::map_logical_viewport(gx::g_gxState.logicalViewport);
  g_recorder.cachedScissor = gx::map_logical_scissor(gx::g_gxState.logicalScissor);
  push_command(CommandType::SetViewport, Command::Data{.setViewport = g_recorder.cachedViewport});
  push_command(CommandType::SetScissor, Command::Data{.setScissor = g_recorder.cachedScissor});
}

webgpu::TextureWithSampler xfb_present_source() {
  return g_xfb.view ? g_xfb : current_frame_packet().efb.present_source();
}

// RL-NX (Stage173): the part of xfb_present_source() that holds the picture
ClipRect xfb_present_rect() {
  if (g_xfb.view) {
    return g_xfbRect;
  }
  const auto& size = current_frame_packet().efb.present_source().size;
  return {0, 0, static_cast<int32_t>(size.width), static_cast<int32_t>(size.height)};
}

void record_xfb_present(imgui::DrawData drawData, wgpu::BindGroup rmlBindGroup, bool rmlOverlay) {
  auto& frame = current_frame_packet();
  const auto& efb = frame.efb;
  if (!efb.xfb.state) {
    return;
  }

  const bool resample = !rmlBindGroup || rmlOverlay;
  // Letterbox fill (AuroraSetLetterboxFill, widescreen): a composed XFB shorter than the logical
  // frame buffer is presented at the frame buffer's full height. Clearly letterboxed ones
  // (cinematics) also get a taller framing (letterbox_factor); slightly short ones (e.g. 450
  // of 480 lines, drawn with a 4:3 projection all the same) are just stretched, which also
  // gives them their intended proportions.
  float scaleY = 1.f;
  const auto& gxs = gx::g_gxState;
  if (gxs.letterboxFill && g_xfb.view && gxs.xfbHeight != 0) {
    const float logicalHeight = static_cast<float>(gx::logical_fb_size().y);
    const float lines = static_cast<float>(gxs.xfbHeight);
    if (lines < logicalHeight) {
      scaleY = logicalHeight / lines;
    }
  }
  auto request = record_present(efb.xfb, xfb_present_source(), resample, scaleY);
  request.primary = true;
  request.imguiDrawData = std::move(drawData);
  request.rmlBindGroup = std::move(rmlBindGroup);
  request.rmlOverlay = rmlOverlay;
  frame.presents.push_back(std::move(request));
}

RecordedFrame end_recording() {
  gx::scene::native_scene_frame_end(); // RL-NX: Quiesce workers before mapped frame retirement.
  CHECK(g_recorder.active(), "No active recording session");
  AURORA_ASSERT(!g_recorder.inOffscreen, "end_frame called while offscreen rendering is active");
  AURORA_ASSERT(g_recorder.currentRenderPass == UINT32_MAX,
                "end_frame called before finish finalized the current render pass");
  auto& frame = g_recorder.frame();
  frame.stats.drawCallCount = g_recorder.drawCallCount;
  frame.stats.mergedDrawCallCount = g_recorder.mergedDrawCallCount;

#ifdef __SWITCH__
  s145::traffic.publish(frame.verts.size(),frame.indices.size(),frame.storage.size(),frame.uniforms.size());
#endif
  frame.stats.lastVertSize = frame.verts.size();
  frame.stats.lastUniformSize = frame.uniforms.size();
  frame.stats.lastIndexSize = frame.indices.size();
  frame.stats.lastStorageSize = frame.storage.size();
  frame.stats.lastTextureUploadSize = frame.textureUpload.size();
  if (g_droppedDraws != 0) {
    Log.warn("frame buffers full: {} draws dropped (verts {}/{} indices {}/{} uniforms {}/{} storage {}/{})",
             g_droppedDraws, frame.verts.size(), frame.verts.capacity(), frame.indices.size(),
             frame.indices.capacity(), frame.uniforms.size(), frame.uniforms.capacity(), frame.storage.size(),
             frame.storage.capacity());
    g_droppedDraws = 0;
  }

  for (auto& array : gx::g_gxState.arrays) {
    array.cachedRange = {};
  }
#if defined(AURORA_GFX_DEBUG_GROUPS)
  if (!g_recorder.debugGroupStack.empty()) {
    for (auto& item : std::ranges::reverse_view(g_recorder.debugGroupStack)) {
      Log.warn("Debug group was not popped at end of frame: {}", item);
    }
    g_recorder.debugGroupStack.clear();
  }
#endif
  const RecordedFrame recorded{.packet = g_recorder.packet, .frameSlot = g_recorder.frameSlot};
  g_recorder.packet = nullptr;
  g_recorder.frameSlot = 0;
  g_offscreenCache.end_frame();
  TracyPlot("aurora: offscreenCacheBytes", static_cast<int64_t>(g_offscreenCache.cached_bytes()));
  TracyPlot("aurora: offscreenCacheEntries", static_cast<int64_t>(g_offscreenCache.cached_count()));
  return recorded;
}

void shutdown_recording() {
  gx::scene::native_scene_frame_end(); // RL-NX: No outstanding writes during recorder teardown.
  for (auto& pool : g_passSnapshotPools) {
    pool = {};
  }
  for (auto& pool : g_presentPools) {
    pool = {};
  }
  g_xfb = {};
  g_xfbCopy = {}; // RL-NX (Stage173)
  g_xfbIsEfb = false;
  g_efbSwap = {};
  g_recorder.currentRenderPass = UINT32_MAX;
  g_offscreenCache.clear();
  g_recorder.offscreenColor = {};
  g_recorder.offscreenDepth = {};
  g_recorder.suspendedEfbPass.reset();
  g_recorder.inOffscreen = false;
  g_recorder.packet = nullptr;
  g_recorder.frameSlot = 0;
  g_recorder.suppressRenderWorker = false;
  g_recorder.normalRequested = false;
}

namespace testing {

webgpu::TextureWithSampler recorded_present_source(PresentTargetId target) {
  if (!g_recorder.active()) {
    return {};
  }
  for (const auto& request : g_recorder.frame().presents) {
    if (request.target.id == target) {
      return request.source;
    }
  }
  return {};
}

void suppress_render_worker(bool suppress) noexcept { g_recorder.suppressRenderWorker = suppress; }

void seed_offscreen_cache(uint32_t width, uint32_t height, wgpu::TextureFormat colorFormat,
                          wgpu::TextureFormat depthFormat) {
  const wgpu::Extent3D size{width, height, 1};
  const OffscreenCacheEntry entry{
      .color = {.size = size, .format = colorFormat},
      .depth = {.size = size, .format = depthFormat},
  };
  g_offscreenCache.insert({width, height, colorFormat, depthFormat}, entry, entry.size_bytes());
}

OffscreenCacheStats offscreen_cache_stats() noexcept {
  return {.bytes = g_offscreenCache.cached_bytes(), .entries = g_offscreenCache.cached_count()};
}

bool is_offscreen_cached(uint32_t width, uint32_t height, wgpu::TextureFormat colorFormat,
                         wgpu::TextureFormat depthFormat) {
  return g_offscreenCache.contains({width, height, colorFormat, depthFormat});
}

} // namespace testing

void increment_merged_draw_count(unsigned count) noexcept {
  if (g_recorder.active()) {
    g_recorder.mergedDrawCallCount+=count;
  }
}

#ifdef AURORA_GFX_DEKO3D
// RL-NX (Stage133): Register a deduplicated DirectTexSet in the active recording FramePacket.
// Pins each unique WGPUTextureView once per frame (512-slot per-frame dedup) so views stay alive
// across frame_overlap=1 until the FramePacket is reset after wgpuQueueSubmit.
uint32_t register_direct_tex_set(uint8_t usedMask, const std::array<WGPUTextureView, 8>& views,
                                 const std::array<WGPUSampler, 8>& samplers) noexcept {
  auto& frame = g_recorder.frame();
  if (frame.retainedTexViews.capacity() < 256) frame.retainedTexViews.reserve(256);
  struct ViewPinSlot {
    WGPUTextureView view = nullptr;
    uint64_t frameId = UINT64_MAX;
  };
  // RL-NX (Stage166): 1024-slot dedup prevents duplicate AddRef/Release pairs on >400-view frames.
  static std::array<ViewPinSlot, 1024> s_viewPinCache{};
  const uint64_t fid = frame.frameId;
  for (unsigned m = usedMask; m != 0; m &= m - 1u) {
    const uint32_t i = static_cast<uint32_t>(__builtin_ctz(m));
    WGPUTextureView v = views[i];
    if (!v) continue;
    const size_t h = ((reinterpret_cast<uintptr_t>(v) >> 5) ^ (reinterpret_cast<uintptr_t>(v) >> 15)) & 1023u;
    bool pinned = false;
    for (size_t p = 0; p < 4; ++p) {
      auto& slot = s_viewPinCache[(h + p) & 1023u];
      if (slot.frameId == fid && slot.view == v) {
        pinned = true;
        break;
      }
      if (slot.frameId != fid) {
        slot = {v, fid};
        wgpuTextureViewAddRef(v);
        frame.retainedTexViews.push_back(wgpu::TextureView::Acquire(v));
        pinned = true;
        break;
      }
    }
    if (!pinned) {
      s_viewPinCache[h] = {v, fid};
      wgpuTextureViewAddRef(v);
      frame.retainedTexViews.push_back(wgpu::TextureView::Acquire(v));
    }
  }
  if (!frame.directTexSets.push_back(kd::direct::DirectTexSet{usedMask, views, samplers})) // RL-NX (Stage173)
    FATAL("more than {} texture sets in a frame", frame.directTexSets.size());
  return static_cast<uint32_t>(frame.directTexSets.size()); // 1-based ID
}
#endif

} // namespace detail

void queue_texture_upload(TextureUpload upload) {
  if (g_recorder.currentRenderPass != UINT32_MAX) {
    AURORA_ASSERT(!current_render_passes()[g_recorder.currentRenderPass].sealed,
                  "Attempted to append texture upload to sealed render pass {}", g_recorder.currentRenderPass);
  }
  current_frame_packet().textureUploads.emplace_back(std::move(upload));
}

void queue_texture_upload_data(const uint8_t* data, uint32_t bytesPerRow, uint32_t rowsPerImage,
                               wgpu::TexelCopyTextureInfo tex, wgpu::Extent3D size) {
  const auto copyBytesPerRow = AURORA_ALIGN(bytesPerRow, 256);
  auto& frame = current_frame_packet();
  if (frame.textureUpload.size() + copyBytesPerRow * rowsPerImage <= TextureUploadSize) {
    const auto range = push_texture_data(data, bytesPerRow, rowsPerImage);
    const wgpu::TexelCopyBufferLayout layout{
        .offset = range.offset,
        .bytesPerRow = bytesPerRow,
        .rowsPerImage = rowsPerImage,
    };
    queue_texture_upload(TextureUpload{layout, std::move(tex), size});
    return;
  }

  const uint64_t uploadSize = copyBytesPerRow * rowsPerImage;
  const wgpu::BufferDescriptor descriptor{
      .label = "Overflow Texture Upload Buffer",
      .usage = wgpu::BufferUsage::MapWrite | wgpu::BufferUsage::CopySrc,
      .size = uploadSize,
      .mappedAtCreation = true,
  };
  auto buffer = webgpu::g_device.CreateBuffer(&descriptor);
  auto* dst = static_cast<uint8_t*>(buffer.GetMappedRange(0, uploadSize));
  for (uint32_t row = 0; row < rowsPerImage; ++row) {
    memcpy(dst, data, bytesPerRow);
    data += bytesPerRow;
    dst += copyBytesPerRow;
  }
  buffer.Unmap();

  const wgpu::TexelCopyBufferLayout layout{
      .offset = 0,
      .bytesPerRow = bytesPerRow,
      .rowsPerImage = rowsPerImage,
  };
  queue_texture_upload(TextureUpload{layout, std::move(tex), size, std::move(buffer)});
}

void queue_texture_copy(wgpu::TexelCopyTextureInfo src, wgpu::TexelCopyTextureInfo dst, wgpu::Extent3D size) {
  ZoneScoped;
  auto& frame = current_frame_packet();
  if (g_recorder.currentRenderPass != UINT32_MAX) {
    enqueue_pass(frame, g_recorder.currentRenderPass);
    g_recorder.currentRenderPass = UINT32_MAX;
  }

  const auto copyIndex = static_cast<uint32_t>(frame.textureCopies.size());
  frame.textureCopies.emplace_back(TextureCopy{
      .src = std::move(src),
      .dst = std::move(dst),
      .size = size,
  });
  const auto opIndex = static_cast<uint32_t>(frame.ops.size());
  frame.ops.emplace_back(capture_frame_op(frame, FrameOpType::TextureCopy, copyIndex));
  enqueue_op(frame, opIndex);
}

void begin_color_pass(const ColorPassDescriptor& desc) {
  ZoneScoped;
  auto& frame = current_frame_packet();
  if (g_recorder.currentRenderPass != UINT32_MAX) {
    enqueue_pass(frame, g_recorder.currentRenderPass);
  }

  RenderPass pass{
      .label = desc.label != nullptr ? desc.label : "",
      .depthStencilView = desc.depthStencilView,
      .depthStencilFormat = desc.depthStencilFormat,
      .msaaSamples = desc.sampleCount,
      .clearDepthValue = desc.depthClearValue,
      .depthLoadOp = desc.depthLoadOp,
      .depthStoreOp = desc.depthStoreOp,
      .stencilLoadOp = desc.stencilLoadOp,
      .stencilStoreOp = desc.stencilStoreOp,
      .stencilClearValue = desc.stencilClearValue,
      .clearDepth = desc.depthLoadOp == wgpu::LoadOp::Clear,
      .hasDepth = desc.hasDepth,
      .hasStencil = desc.hasStencil,
  };
  set_single_color_target(pass, desc.colorFormat, desc.targetSize, desc.colorView, desc.resolveView);
  auto& color = pass.colorAttachments[SceneColorAttachmentIndex];
  color.clearValue = {
      static_cast<float>(desc.clearColor.r),
      static_cast<float>(desc.clearColor.g),
      static_cast<float>(desc.clearColor.b),
      static_cast<float>(desc.clearColor.a),
  };
  color.loadOp = desc.colorLoadOp;
  color.storeOp = desc.colorStoreOp;
  color.clear = desc.colorLoadOp == wgpu::LoadOp::Clear;
  // RL-NX (Stage134): Reuse pre-allocated RenderPass::commands capacity from FramePacket pool.
  if (!frame.recycledCommandVecs.empty()) {
    pass.commands = std::move(frame.recycledCommandVecs.back());
    frame.recycledCommandVecs.pop_back();
    pass.commands.clear();
  } else {
    pass.commands.reserve(256);
  }
  frame.renderPasses.emplace_back(std::move(pass));
  g_recorder.currentRenderPass = static_cast<uint32_t>(frame.renderPasses.size() - 1);

  g_recorder.cachedViewport = {
      0.f, 0.f, static_cast<float>(desc.targetSize.width), static_cast<float>(desc.targetSize.height), 0.f, 1.f};
  g_recorder.cachedScissor = {0, 0, static_cast<int32_t>(desc.targetSize.width),
                              static_cast<int32_t>(desc.targetSize.height)};
  push_command(CommandType::SetViewport, Command::Data{.setViewport = g_recorder.cachedViewport});
  push_command(CommandType::SetScissor, Command::Data{.setScissor = g_recorder.cachedScissor});
}

void end_color_pass() {
  ZoneScoped;
  if (g_recorder.currentRenderPass == UINT32_MAX) {
    return;
  }
  enqueue_pass(current_frame_packet(), g_recorder.currentRenderPass);
  g_recorder.currentRenderPass = UINT32_MAX;
}

// RL-NX: Match the same encoder tag used by get_last_draw_command.
#ifdef AURORA_GFX_DEKO3D
bool detail::is_gx_draw(const DrawCommand& draw) noexcept {
  return draw.encoder == encode_draw<gx::render, gx::DrawData> || detail::is_scene_draw(draw);
}

// RL-NX: Distinguish ready native draws without decoding or reconstructing their state.
bool detail::is_scene_draw(const DrawCommand& draw) noexcept {
  return draw.encoder == encode_draw<gx::render_scene, gx::SceneDrawRef>;
}
const gx::SceneDrawData& detail::scene_draw_payload(DrawCommand& draw) noexcept {
  return *inline_payload<gx::SceneDrawRef>(draw.payload.data()).draw; // RL-NX: Frame-held immutable lease.
}
const gx::DrawData& detail::gx_draw_payload(DrawCommand& draw) noexcept {
  return inline_payload<gx::DrawData>(draw.payload.data());
}

// RL-NX: EFB copies can put a partial clear before the following GX geometry.
bool detail::is_clear_draw(const DrawCommand& draw) noexcept {
  return draw.encoder == encode_draw<clear::render, clear::DrawData>;
}

const clear::DrawData& detail::clear_draw_payload(DrawCommand& draw) noexcept {
  return inline_payload<clear::DrawData>(draw.payload.data());
}
#endif

template <>
gx::DrawData* get_last_draw_command() {
  if (g_recorder.currentRenderPass >= current_render_passes().size()) {
    return nullptr;
  }
  auto& last = current_render_passes()[g_recorder.currentRenderPass].commands.back();
  if (last.type != CommandType::Draw || last.data.draw.encoder != encode_draw<gx::render, gx::DrawData>) {
    return nullptr;
  }
  auto* draw = &inline_payload<gx::DrawData>(last.data.draw.payload.data());
  if (draw->immediateData.tileRecords) return nullptr; // RL-NX (Stage173): nothing may be appended to a tile draw
  // RL-NX (Stage148): every merge appends right after the draw's vertex (and index) range, which the
  // merge sites CHECK. A draw replaying a mesh range pushed earlier in the frame does not end at the
  // buffer tail, so it is never offered for merging.
  const auto& f = current_frame_packet();
  if (draw->vertRange.offset + draw->vertRange.size != f.verts.size() ||
      (draw->idxRange.size != 0 && draw->idxRange.offset + draw->idxRange.size != f.indices.size())) {
    return nullptr;
  }
  return draw;
}

#if defined(RL_NX_PCTEST)
const uint8_t* recorded_bytes(bool storage, uint32_t offset) noexcept {
  const auto& f = current_frame_packet();
  return (storage ? f.storage : f.verts).data() + offset;
}
#endif
// RL-NX (Stage186): for piece draws, which need only their indices to end at the buffer's end.
gx::DrawData* last_gx_draw(bool indicesAtEnd) noexcept {
  if (g_recorder.currentRenderPass >= current_render_passes().size()) return nullptr;
  auto& commands = current_render_passes()[g_recorder.currentRenderPass].commands;
  if (commands.empty()) return nullptr;
  auto& last = commands.back();
  if (last.type != CommandType::Draw || last.data.draw.encoder != encode_draw<gx::render, gx::DrawData>) return nullptr;
  auto* draw = &inline_payload<gx::DrawData>(last.data.draw.payload.data());
  if (indicesAtEnd && draw->idxRange.offset + draw->idxRange.size != current_frame_packet().indices.size()) return nullptr;
  return draw;
}

// RL-NX (Stage173): adds a texture and index range to the tile draw just recorded. False: there is none.
bool append_tile_part(uint32_t tileRecords, BindGroupRef group, uint32_t texSet, uint32_t first, uint32_t count) {
  if (g_recorder.currentRenderPass >= current_render_passes().size()) return false;
  auto& commands = current_render_passes()[g_recorder.currentRenderPass].commands;
  if (commands.empty() || commands.back().type != CommandType::Draw ||
      commands.back().data.draw.encoder != encode_draw<gx::render, gx::DrawData>) return false;
  auto& draw = inline_payload<gx::DrawData>(commands.back().data.draw.payload.data());
  if (!tileRecords || draw.immediateData.tileRecords != tileRecords) return false;
  if ((uint64_t(first) + count) * 2u > draw.idxRange.size) return false; // RL-NX (Stage175): outside the draw's indices
  auto& parts = current_frame_packet().drawParts;
  const uint32_t at = parts.size();
  if (draw.vertRange.size && draw.vertRange.offset + draw.vertRange.size != at) return false;
  if (!parts.push_back({group, texSet, first, count})) return false;
  if (!draw.vertRange.size) draw.vertRange.offset = at;
  ++draw.vertRange.size;
  return true;
}

Vec2<uint32_t> get_render_target_size() noexcept {
  if (g_recorder.currentRenderPass < current_render_passes().size()) {
    const auto& size =
        current_render_passes()[g_recorder.currentRenderPass].colorAttachments[SceneColorAttachmentIndex].size;
    return {size.width, size.height};
  }
  const auto windowSize = window::get_window_size();
  return {windowSize.fb_width, windowSize.fb_height};
}

void set_viewport(const Viewport& cmd) noexcept {
  gx::scene::native_scene_barrier(); // RL-NX: Preserve pending native/legacy order.
  if (cmd != g_recorder.cachedViewport) {
    push_command(CommandType::SetViewport, Command::Data{.setViewport = cmd});
    g_recorder.cachedViewport = cmd;
  }
}

void set_scissor(const ClipRect& cmd) noexcept {
  gx::scene::native_scene_barrier(); // RL-NX: Preserve pending native/legacy order.
  if (cmd != g_recorder.cachedScissor) {
    push_command(CommandType::SetScissor, Command::Data{.setScissor = cmd});
    g_recorder.cachedScissor = cmd;
  }
}

template <>
void push_draw_command(const clear::DrawData& data) { // RL-NX (Stage162): match const& primary template
  push_draw_command(make_draw_command<clear::render>(data));
}

template <>
PipelineRef pipeline_ref(const clear::PipelineConfig& config) {
  return find_pipeline(config, get_render_target_layout(), gx::g_gxState.drawsBlocking);
}

static bool push_clear_draw(ClipRect rect, bool clearColor, bool clearAlpha, bool clearDepth,
                            Vec4<float> clearColorValue, float clearDepthValue) {
  if (rect.width <= 0 || rect.height <= 0 || !(clearColor || clearAlpha || clearDepth)) {
    return false;
  }
  push_draw_command(clear::DrawData{
      .pipeline = pipeline_ref(clear::PipelineConfig{
          .clearColor = clearColor,
          .clearAlpha = clearAlpha,
          .clearDepth = clearDepth,
      }),
      .color =
          wgpu::Color{
              .r = clearColorValue.x(),
              .g = clearColorValue.y(),
              .b = clearColorValue.z(),
              .a = clearColorValue.w(),
          },
      .depth = clearDepthValue,
      .rect = rect,
  });
  return true;
}

static void resume_pass_after_copy(const RenderPass& prevPass, ClipRect rect, bool clearColor, bool clearAlpha,
                                   bool clearDepth, Vec4<float> clearColorValue, float clearDepthValue,
                                   int32_t xfbDstY = -1) {
  const auto msaaSamples = prevPass.msaaSamples;
  const auto& targetSize = prevPass.colorAttachments[SceneColorAttachmentIndex].size;
  const auto left = std::clamp<int32_t>(rect.x, 0, static_cast<int32_t>(targetSize.width));
  const auto top = std::clamp<int32_t>(rect.y, 0, static_cast<int32_t>(targetSize.height));
  const auto right = std::clamp<int32_t>(rect.x + rect.width, left, static_cast<int32_t>(targetSize.width));
  const auto bottom = std::clamp<int32_t>(rect.y + rect.height, top, static_cast<int32_t>(targetSize.height));
  const ClipRect clearRect{.x = left, .y = top, .width = right - left, .height = bottom - top};
  const bool fullTarget = left == 0 && top == 0 && right == targetSize.width && bottom == targetSize.height;
  // RL-NX: the same two decisions the pass and the clear draw below make, kept here for R2_DEPTH_LOG. The
  // draw count is taken now: emplace_back below may reallocate the pass vector and invalidate prevPass.
  const size_t endDraws = prevPass.commands.size();
  const bool passDepthClear = clearDepth && fullTarget;
  const bool depthClearDraw = clearDepth && !fullTarget;
  RenderPass newPass{
      .label = pass_label(g_recorder.inOffscreen ? "Offscreen" : "EFB"),
      .colorAttachments = prevPass.colorAttachments,
      .colorAttachmentCount = prevPass.colorAttachmentCount,
      .depthStencilView = prevPass.depthStencilView,
      .depthStencilFormat = prevPass.depthStencilFormat,
      .copySourceTexture = prevPass.copySourceTexture,
      .copySourceView = prevPass.copySourceView,
      .copySourceDepthView = prevPass.copySourceDepthView,
      .copySourceNormalTexture = prevPass.copySourceNormalTexture,
      .msaaSamples = msaaSamples,
      .clearDepthValue = clearDepthValue,
      .clearDepth = passDepthClear,
      .hasDepth = prevPass.hasDepth,
      .hasStencil = prevPass.hasStencil,
  };
  const bool fullColorClear = clearColor && clearAlpha && fullTarget;
  for (uint32_t i = 0; i < newPass.colorAttachmentCount; ++i) {
    auto& color = newPass.colorAttachments[i];
    color.loadOp = wgpu::LoadOp::Undefined;
    if (color.semantic == ColorAttachmentSemantic::Normal && passDepthClear) {
      color.clear = true;
    } else {
      color.clear = false;
    }
  }
  if (fullColorClear) {
    auto& sceneColor = newPass.colorAttachments[SceneColorAttachmentIndex];
    sceneColor.clear = true;
    sceneColor.clearValue = clearColorValue;
  }
  const bool colorClearDraw = clearColor && !fullColorClear;
  newPass.commands.reserve(8192);  // RL-NX (Stage127): Prevent mid-frame reallocation/memmove on 4300+ draw Hoth passes.
  current_render_passes().emplace_back(std::move(newPass));
  ++g_recorder.currentRenderPass;

  push_clear_draw(clearRect, colorClearDraw, clearAlpha && !fullColorClear, depthClearDraw, clearColorValue,
                  clearDepthValue);
  push_command(CommandType::SetViewport, Command::Data{.setViewport = g_recorder.cachedViewport});
  push_command(CommandType::SetScissor, Command::Data{.setScissor = g_recorder.cachedScissor});

  // RL-NX: R2_DEPTH_LOG - after the pass and its clear draw are decided, so the line reports what the GPU will
  // actually do: passDepthClear is the depth attachment's LoadOp::Clear, depthDraw a full-buffer clear draw in
  // this pass, and both false means the next half draws over whatever depth the XFB copy found. scored half
  // index restarts at each frame, so "half 0" and "half 1" are the frame's top and bottom 640x226 passes.
  if (depth_log_enabled()) {
    static uint32_t s_loggedFrame = UINT32_MAX;
    static uint32_t s_loggedHalf = 0;
    const uint32_t frameId = g_recorder.packet->frameId;
    if (frameId != s_loggedFrame) {
      s_loggedFrame = frameId;
      s_loggedHalf = 0;
    }
    const int32_t half = xfbDstY >= 0 ? static_cast<int32_t>(s_loggedHalf++) : -1;
    Log.info("[depthclear] frame {} half {} pass {}: copy {},{},{}x{} of {}x{} full={} xfbLine={} draws={} "
             "req color={} alpha={} depth={} -> passDepthClear={} depthDraw={} passColorClear={} colorDraw={} z={:.4f}",
             frameId, half, g_recorder.currentRenderPass, left, top, right - left, bottom - top, targetSize.width,
             targetSize.height, fullTarget, xfbDstY, endDraws, clearColor, clearAlpha, clearDepth,
             passDepthClear, depthClearDraw, fullColorClear, colorClearDraw, clearDepthValue);
  }
}

void resolve_pass_into(TextureHandle texture, ClipRect rect, bool clearColor, bool clearAlpha, bool clearDepth,
                       Vec4<float> clearColorValue, float clearDepthValue, GXTexFmt resolveFormat,
                       GXPixelFmt sourceFormat, ClipRect dstRect) {
  // Resolve current render pass
  auto& prevPass = current_render_passes()[g_recorder.currentRenderPass];
  prevPass.resolveTarget = std::move(texture);
  prevPass.resolveRect = rect;
  prevPass.resolveDstRect = dstRect;
  prevPass.resolveFormat = resolveFormat;
  prevPass.resolveSourceFormat = sourceFormat;
  const auto srcW = static_cast<float>(prevPass.colorAttachments[SceneColorAttachmentIndex].size.width);
  const auto srcH = static_cast<float>(prevPass.colorAttachments[SceneColorAttachmentIndex].size.height);
  const tex_copy_conv::Uniforms uniforms{
      .offset = {static_cast<float>(rect.x) / srcW, static_cast<float>(rect.y) / srcH},
      .scale = {static_cast<float>(rect.width) / srcW, static_cast<float>(rect.height) / srcH},
      .opaqueAlpha = !gx::efb_has_alpha(sourceFormat),
  };
  prevPass.resolveUniformRange = push_uniform(uniforms);
  enqueue_pass(current_frame_packet(), g_recorder.currentRenderPass);
  resume_pass_after_copy(prevPass, rect, clearColor, clearAlpha, clearDepth, clearColorValue, clearDepthValue);
}

void copy_disp(ClipRect rect, bool clearColor, bool clearAlpha, bool clearDepth, Vec4<float> clearColorValue,
               float clearDepthValue, int32_t dstY, uint32_t xfbHeight) {
  auto& prevPass = current_render_passes()[g_recorder.currentRenderPass];
  const auto& color = prevPass.colorAttachments[SceneColorAttachmentIndex];
  const auto left = std::clamp<int32_t>(rect.x, 0, static_cast<int32_t>(color.size.width));
  const auto top = std::clamp<int32_t>(rect.y, 0, static_cast<int32_t>(color.size.height));
  const auto right = std::clamp<int32_t>(rect.x + rect.width, left, static_cast<int32_t>(color.size.width));
  auto bottom = std::clamp<int32_t>(rect.y + rect.height, top, static_cast<int32_t>(color.size.height));
  if (xfbHeight != 0) {
    // Composed XFB: this copy fills lines [dstY, dstY + height) of an XFB xfbHeight tall.
    dstY = std::clamp<int32_t>(dstY, 0, static_cast<int32_t>(xfbHeight));
    bottom = std::min<int32_t>(bottom, top + static_cast<int32_t>(xfbHeight) - dstY);
  } else {
    dstY = 0;
  }
  // RL-NX (Stage173): see EfbSwap. Only when the copy makes the whole picture and clears color and depth behind it; what it
  // leaves out (the few overscan lines above and below) is never shown, and is cleared with the rest.
  {
    auto& efb = current_frame_packet().efb;
    const auto w = static_cast<int32_t>(color.size.width), h = static_cast<int32_t>(color.size.height);
    if (efb_swap_enabled() && !g_recorder.inOffscreen && clearColor && clearDepth && left == 0 && right == w && dstY == 0 &&
        bottom - top >= h - h / 8 && (xfbHeight == 0 || bottom - top == static_cast<int32_t>(xfbHeight)) &&
        prevPass.msaaSamples == 1 && prevPass.colorAttachmentCount == 1 && !color.resolveView && efb.layout.sampleCount == 1 &&
        prevPass.copySourceTexture.Get() == efb.color.texture.Get() && efb.resolvedColor.texture &&
        efb.resolvedColor.size.width == color.size.width && efb.resolvedColor.size.height == color.size.height &&
        efb.resolvedColor.format == color.format) {
      if (!g_xfbIsEfb) {
        g_xfbCopy = std::move(g_xfb);
      }
      g_xfb = efb.color;
      g_xfbRect = {left, top, right - left, bottom - top};
      g_xfbIsEfb = true;
      prevPass.presentConsumer = true;
      prevPass.discardable = false;
      enqueue_pass(current_frame_packet(), g_recorder.currentRenderPass);
      std::swap(efb.color, efb.resolvedColor);
      g_efbSwap.swapped = !g_efbSwap.swapped;
      resume_pass_after_copy(prevPass, {0, 0, w, h}, true, true, true, clearColorValue, clearDepthValue,
                             xfbHeight != 0 ? dstY : -1);
      auto& next = current_render_passes()[g_recorder.currentRenderPass];
      auto& nextColor = next.colorAttachments[SceneColorAttachmentIndex];
      nextColor.view = efb.color.view;
      next.copySourceTexture = efb.color.texture;
      next.copySourceView = efb.color.view;
      return;
    }
  }
  if (right > left && bottom > top) {
    const auto height = xfbHeight != 0 ? xfbHeight : static_cast<uint32_t>(bottom - top);
    prevPass.xfbDst = acquire_xfb(static_cast<uint32_t>(right - left), height, color.format).texture;
    prevPass.xfbRect = {.x = left, .y = top, .width = right - left, .height = bottom - top};
    prevPass.xfbDstY = static_cast<uint32_t>(dstY);
  }
  enqueue_pass(current_frame_packet(), g_recorder.currentRenderPass);
  resume_pass_after_copy(prevPass, rect, clearColor, clearAlpha, clearDepth, clearColorValue, clearDepthValue,
                         xfbHeight != 0 ? dstY : -1);
}

void clear_rect(ClipRect rect, bool clearColor, bool clearAlpha, bool clearDepth, Vec4<float> clearColorValue,
                float clearDepthValue) {
  if (!push_clear_draw(rect, clearColor, clearAlpha, clearDepth, clearColorValue, clearDepthValue)) {
    return;
  }
  push_command(CommandType::SetViewport, Command::Data{.setViewport = g_recorder.cachedViewport});
  push_command(CommandType::SetScissor, Command::Data{.setScissor = g_recorder.cachedScissor});
}

void queue_palette_conv(tex_palette_conv::ConvRequest req) {
  auto& renderPass = current_render_passes()[g_recorder.currentRenderPass];
  AURORA_ASSERT(!renderPass.sealed, "Attempted to append palette conversion to sealed render pass {}",
                g_recorder.currentRenderPass);
  renderPass.paletteConvs.push_back(std::move(req));
}

bool is_offscreen() noexcept { return g_recorder.inOffscreen; }

bool has_normal_attachment() noexcept {
  CHECK(g_recorder.currentRenderPass != UINT32_MAX, "has_normal_attachment called outside of a frame");
  const auto& pass = current_render_passes()[g_recorder.currentRenderPass];
  for (uint32_t i = 0; i < pass.colorAttachmentCount; ++i) {
    if (pass.colorAttachments[i].semantic == ColorAttachmentSemantic::Normal) {
      return true;
    }
  }
  return false;
}

RenderTargetLayout get_render_target_layout() noexcept {
  CHECK(g_recorder.currentRenderPass != UINT32_MAX, "get_render_target_layout called outside of a frame");
  return current_render_passes()[g_recorder.currentRenderPass].target_layout();
}

// RL-NX (Stage122): Zero-copy cached layout key for per-draw pipeline validity check.
uint64_t get_render_target_layout_key() noexcept {
  CHECK(g_recorder.currentRenderPass != UINT32_MAX, "get_render_target_layout_key called outside of a frame");
  return current_render_passes()[g_recorder.currentRenderPass].target_layout().key;
}

bool push_custom_draw(DrawTypeId type, const void* payload, size_t payloadSize) {
  if (type == InvalidDrawType) {
    Log.warn("push_custom_draw: invalid draw type");
    return false;
  }
  if (payloadSize > InlineDrawPayloadSize) {
    Log.warn("push_custom_draw: payload size {} exceeds inline payload size {}", payloadSize, InlineDrawPayloadSize);
    return false;
  }
  if (payloadSize > 0 && payload == nullptr) {
    Log.warn("push_custom_draw: non-zero payload size with null payload");
    return false;
  }
  if (!find_runtime_draw_type(type)) {
    Log.warn("push_custom_draw: unregistered draw type {:#x}", type);
    return false;
  }

  gx::fifo::drain();

  if (!g_recorder.active() || g_recorder.currentRenderPass == UINT32_MAX) {
    Log.warn("push_custom_draw: called outside an active render pass");
    return false;
  }

  CustomDrawCommand draw{};
  draw.type = type;
  draw.payloadSize = static_cast<uint32_t>(payloadSize);
  if (payloadSize > 0) {
    std::memcpy(draw.payload.data(), payload, payloadSize);
  }
  push_command(CommandType::CustomDraw, Command::Data{.customDraw = draw});
  ++g_recorder.drawCallCount;
  return true;
}

void begin_offscreen(uint32_t width, uint32_t height) {
  ZoneScoped;
  AURORA_ASSERT(width != 0 && height != 0, "begin_offscreen requires nonzero dimensions ({}x{})", width, height);
  AURORA_ASSERT(g_recorder.active() && g_recorder.currentRenderPass != UINT32_MAX,
                "begin_offscreen called outside of an active recording frame");

  if (g_recorder.inOffscreen) {
    finish_current_offscreen();
  } else {
    suspend_efb();
  }
  start_offscreen(width, height);
}

void end_offscreen() {
  ZoneScoped;
  finish_current_offscreen();
  restore_efb();
}

bool create_pass(uint32_t width, uint32_t height) {
  if (width == 0 || height == 0) {
    Log.warn("create_pass: invalid size {}x{}", width, height);
    return false;
  }

  gx::fifo::drain();

  if (!g_recorder.active() || g_recorder.currentRenderPass == UINT32_MAX) {
    Log.warn("create_pass: called outside an active render pass");
    return false;
  }
  if (g_recorder.inOffscreen) {
    Log.warn("create_pass: an offscreen pass is already active (nesting is unsupported)");
    return false;
  }

  begin_offscreen(width, height);
  return true;
}

bool present_to(PresentTargetId id) {
  gx::fifo::drain();
  if (!g_recorder.active() || g_recorder.currentRenderPass == UINT32_MAX) {
    Log.warn("present_to: called outside an active render pass");
    return false;
  }
  auto& frame = current_frame_packet();
  if (id == xfb_target() || id == frame.efb.xfb.id) {
    Log.warn("present_to: the primary XFB is presented at frame end");
    return false;
  }
  for (const auto& request : frame.presents) {
    if (request.target.id == id) {
      Log.warn("present_to: target has already been presented this frame");
      return false;
    }
  }
  auto target = present::snapshot(id);
  if (!target.state) {
    Log.warn("present_to: invalid or retired target");
    return false;
  }
  auto& pass = current_render_passes()[g_recorder.currentRenderPass];
  pass.presentConsumer = true;
  pass.discardable = false;
  const auto& attachment = pass.colorAttachments[SceneColorAttachmentIndex];
  webgpu::TextureWithSampler source{
      .texture = pass.copySourceTexture,
      .view = pass.copySourceView,
      .size = attachment.size,
      .format = attachment.format,
  };
  enqueue_pass(frame, g_recorder.currentRenderPass);
  frame.presents.push_back(record_present(std::move(target), std::move(source)));
  // Keep the offscreen/EFB selection and viewport/scissor unchanged.
  resume_pass_loading(pass);
  return true;
}

bool resolve_pass(const ResolveDesc& desc, ResolvedTargets& out) {
  out = {};
  gx::fifo::drain();

  if (!g_recorder.active() || g_recorder.currentRenderPass == UINT32_MAX) {
    Log.warn("resolve_pass: called outside an active render pass");
    return false;
  }

  bool wantDepth = desc.depth;
  if (wantDepth && !tex_copy_conv::snapshot_depth_supported()) {
    Log.warn("resolve_pass: depth snapshots are unsupported on this device");
    wantDepth = false;
  }

  auto& prevPass = current_render_passes()[g_recorder.currentRenderPass];
  const uint32_t width = prevPass.colorAttachments[SceneColorAttachmentIndex].size.width;
  const uint32_t height = prevPass.colorAttachments[SceneColorAttachmentIndex].size.height;
  const bool wantNormal = desc.normal && prevPass.copySourceNormalTexture;
  if (desc.normal && !g_recorder.inOffscreen && !webgpu::g_graphicsConfig.normalBuffer && webgpu::g_hasCoreFeatures &&
      webgpu::g_graphicsConfig.msaaSamples == 1) {
    g_recorder.normalRequested = true;
  }
  // Requesting no snapshots is a plain pass break (or offscreen close, discarding its output).
  if (desc.color || wantDepth || wantNormal) {
    auto& entry = acquire_pass_snapshot(width, height, desc.color, wantDepth, wantNormal);
    if (desc.color) {
      prevPass.snapshotColorDst = entry.color.texture;
      out.colorTexture = entry.color.texture;
      out.color = entry.color.view;
      out.colorFormat = entry.color.format;
    }
    if (wantDepth) {
      prevPass.snapshotDepthDst = entry.depth.view;
      out.depthTexture = entry.depth.texture;
      out.depth = entry.depth.view;
    }
    if (wantNormal) {
      prevPass.snapshotNormalDst = entry.normal.texture;
      out.normalTexture = entry.normal.texture;
      out.normal = entry.normal.view;
    }
  }
  out.width = width;
  out.height = height;

  if (g_recorder.inOffscreen) {
    // Seal the offscreen pass and resume the EFB.
    end_offscreen();
    return true;
  }

  // Seal the current EFB pass and continue on a new one that loads the existing contents.
  // EFB writes persist into the loading continuation, so content keeps the pass alive even
  // without a consumer.
  prevPass.discardable = !prevPass.has_consumer() && !prevPass.has_content();
  enqueue_pass(current_frame_packet(), g_recorder.currentRenderPass);
  resume_pass_loading(prevPass);
  return true;
}

bool readback::capture_color(StreamHandle stream, uint64_t key, uint32_t* widthOut, uint32_t* heightOut) {
  gx::fifo::drain();
  if (!g_recorder.active() || g_recorder.currentRenderPass == UINT32_MAX || !valid_stream(stream)) {
    return false;
  }

  auto& pass = current_render_passes()[g_recorder.currentRenderPass];
  const auto& color = pass.colorAttachments[SceneColorAttachmentIndex];
  if (!pass.copySourceTexture || !color.size.width || !color.size.height) {
    return false;
  }
  if (color.format != wgpu::TextureFormat::RGBA8Unorm && color.format != wgpu::TextureFormat::BGRA8Unorm) {
    return false;
  }

  const auto bytes = uint64_t{color.size.width} * color.size.height * 4;
  if (bytes > UINT32_MAX) {
    return false;
  }
  auto job = create_job(stream, next_sequence(stream), JobKind::Color,
                        {{
                            .key = key,
                            .payloadSize = static_cast<uint32_t>(bytes),
                        }},
                        static_cast<uint32_t>(bytes));
  if (!job) {
    return false;
  }

  job->colorTexture = pass.copySourceTexture;
  job->colorWidth = color.size.width;
  job->colorHeight = color.size.height;
  job->colorRowPitch = AURORA_ALIGN(color.size.width * 4, 256);
  job->colorFormat = color.format;
  job->packet->imageWidth = color.size.width;
  job->packet->imageHeight = color.size.height;
  if (widthOut) {
    *widthOut = color.size.width;
  }
  if (heightOut) {
    *heightOut = color.size.height;
  }

  pass.presentConsumer = true;
  pass.discardable = false;
  enqueue_pass(current_frame_packet(), g_recorder.currentRenderPass);
  resume_pass_loading(pass);
  return push_readback_op(std::move(job), false);
}

ReadbackCapture readback_capture() noexcept {
  if (!g_recorder.active() || g_recorder.currentRenderPass == UINT32_MAX) {
    return {};
  }
  const auto& pass = current_render_passes()[g_recorder.currentRenderPass];
  const auto& size = pass.colorAttachments[SceneColorAttachmentIndex].size;
  return {
      .active = true,
      .offscreen = g_recorder.inOffscreen,
      .width = size.width,
      .height = size.height,
  };
}

bool push_readback_op(std::shared_ptr<readback::Job> job, bool efbSource) {
  if (!g_recorder.active() || g_recorder.currentRenderPass == UINT32_MAX || !job) {
    return false;
  }
  auto& frame = current_frame_packet();
  if (efbSource) {
    if (g_recorder.inOffscreen) {
      return false;
    }
    auto& pass = current_render_passes()[g_recorder.currentRenderPass];
    job->depthView = pass.copySourceDepthView;
    job->colorView = pass.copySourceView;
    if (pass.has_content()) {
      pass.discardable = !pass.has_consumer() && !pass.has_content();
      enqueue_pass(frame, g_recorder.currentRenderPass);
      resume_pass_loading(pass);
    }
  }
  const auto taskIndex = static_cast<uint32_t>(frame.readbackTasks.size());
  frame.readbackTasks.emplace_back(ReadbackTask{.job = std::move(job)});
  const auto opIndex = static_cast<uint32_t>(frame.ops.size());
  frame.ops.emplace_back(capture_frame_op(frame, FrameOpType::Readback, taskIndex));
  enqueue_op(frame, opIndex);
  return true;
}

bool push_encoder_task(EncoderTaskId type, const void* payload, size_t payloadSize) {
  if (type == InvalidEncoderTask) {
    Log.warn("push_encoder_task: invalid encoder task type");
    return false;
  }
  if (payloadSize > InlineDrawPayloadSize) {
    Log.warn("push_encoder_task: payload size {} exceeds inline payload size {}", payloadSize, InlineDrawPayloadSize);
    return false;
  }
  if (payloadSize > 0 && payload == nullptr) {
    Log.warn("push_encoder_task: non-zero payload size with null payload");
    return false;
  }
  if (!find_runtime_encoder_task_type(type)) {
    Log.warn("push_encoder_task: unregistered encoder task type {:#x}", type);
    return false;
  }

  gx::fifo::drain();

  if (!g_recorder.active() || g_recorder.currentRenderPass == UINT32_MAX) {
    Log.warn("push_encoder_task: called outside an active render pass");
    return false;
  }
  if (g_recorder.inOffscreen) {
    Log.warn("push_encoder_task: unsupported while an offscreen pass is active");
    return false;
  }

  // Seal the current EFB pass, record the task between it and a continuation
  // pass that loads the existing contents. EFB writes persist into the continuation, so
  // content keeps the sealed pass alive even without a consumer.
  auto& frame = current_frame_packet();
  auto& prevPass = current_render_passes()[g_recorder.currentRenderPass];
  prevPass.discardable = !prevPass.has_consumer() && !prevPass.has_content();
  enqueue_pass(frame, g_recorder.currentRenderPass);

  const auto taskIndex = static_cast<uint32_t>(frame.encoderTasks.size());
  auto& task = frame.encoderTasks.emplace_back(EncoderTask{.type = type});
  task.payloadSize = static_cast<uint32_t>(payloadSize);
  if (payloadSize > 0) {
    std::memcpy(task.payload.data(), payload, payloadSize);
  }
  const auto opIndex = static_cast<uint32_t>(frame.ops.size());
  frame.ops.emplace_back(capture_frame_op(frame, FrameOpType::EncoderTask, taskIndex));
  enqueue_op(frame, opIndex);

  resume_pass_loading(prevPass);
  return true;
}

// RL-NX: Submission owner publishes a ready packet; existing frame order/retirement applies.
bool reserve_scene_constants(const gx::scene::ConstantLayout& layout, std::array<Range,5>& ranges, std::array<gx::scene::ConstantSpan,5>& spans) {
  if (!check_recording("reserve_scene_constants")) return false;
  auto& frame=current_frame_packet();
  // RL-NX: Async outputs require the fixed mapped frame allocation, not reallocatable host storage.
  if (frame.uniforms.owned()) return false;
  const auto alignment=detail::resources().limits.minUniformBufferOffsetAlignment;
  size_t needed=gx::MaxUniformSize;
  for (auto size:layout.sizes) {
    if (size<16 || size>gx::MaxUniformSize) return false;
    needed+=size+alignment;
  }
  if (!frame_has_room(0,0,needed,0)) return false;
  for (size_t i=0;i<5;++i) ranges[i]=map(frame.uniforms,layout.sizes[i],alignment);
  for (size_t i=0;i<5;++i) spans[i]={frame.uniforms.data()+ranges[i].offset,ranges[i].size};
  return true;
}
// RL-NX (Stage81): A ready native batch must have a live unsealed destination pass.
uint64_t scene_recording_id()noexcept {
  if(!g_recorder.active()||g_recorder.currentRenderPass>=current_render_passes().size()||current_render_passes()[g_recorder.currentRenderPass].sealed)return 0;
  return current_frame_packet().frameId;
}
bool reserve_scene_blocks(std::span<const uint32_t> sizes,std::span<const uint32_t> storageSizes,std::vector<Range>& ranges,std::vector<gx::scene::ConstantSpan>& spans,std::vector<Range>& storageRanges,std::vector<gx::scene::ConstantSpan>& storageSpans){
  if(!scene_recording_id())return false;
  auto& frame=current_frame_packet();if(frame.uniforms.owned()||frame.storage.owned())return false;
  const auto ua=detail::resources().limits.minUniformBufferOffsetAlignment,sa=detail::resources().limits.minStorageBufferOffsetAlignment;
  uint64_t needed=gx::MaxUniformSize,storage=0;
  for(auto size:sizes){if(size<16||size>gx::MaxUniformSize)return false;needed+=uint64_t(size)+ua;}
  for(auto size:storageSizes){if(!size)return false;storage+=uint64_t(size)+sa;}
  if(needed>UniformBufferSize||storage>StorageBufferSize||!frame_has_room(0,0,size_t(needed),size_t(storage)))return false;
  ranges.clear();spans.clear();storageRanges.clear();storageSpans.clear();
  ranges.reserve(sizes.size());spans.reserve(sizes.size());storageRanges.reserve(storageSizes.size());storageSpans.reserve(storageSizes.size());
  for(auto size:sizes){auto range=map(frame.uniforms,size,ua);ranges.push_back(range);spans.push_back({frame.uniforms.data()+range.offset,range.size});}
  for(auto size:storageSizes){auto range=map(frame.storage,size,sa);storageRanges.push_back(range);storageSpans.push_back({frame.storage.data()+range.offset,range.size});}
  return true;
}
bool validate_scene_batch(std::span<const gx::SceneDrawData> batch){
  if(!scene_recording_id())return false;
  const auto alignment=detail::resources().limits.minUniformBufferOffsetAlignment;
  for (const auto& draw:batch) {
    // RL-NX (Stage90): Transient immediate scene draws have geometry==nullptr and bind frame indices/verts.
    if (!draw.textureGroup || !draw.preparedPipeline.main || !draw.instanceCount) return false;
    const auto indexBytes = draw.geometry ? draw.geometry->source().indices.size() : current_frame_packet().indices.size();
    if (draw.indexCount && ((draw.idxRange.offset&1) || draw.idxRange.offset>indexBytes ||
        uint64_t(draw.indexCount)*2>draw.idxRange.size || draw.idxRange.size>indexBytes-draw.idxRange.offset)) return false;
    for (size_t i=0;i<5;++i) {
      const auto offset=draw.constantOffsets[i],size=draw.constantSizes[i];
      if (size<16 || size>gx::MaxUniformSize || (alignment && offset%alignment) ||
          uint64_t(offset)+size>current_frame_packet().uniforms.size() || uint64_t(offset)+gx::MaxUniformSize>UniformBufferSize) return false;
    }
  }
  return true;
}
bool push_scene_batch(std::unique_ptr<std::vector<gx::SceneDrawData>> batch) {
  gx::scene::native_scene_barrier(); // RL-NX: Public direct ingress is ordered with queued native work.
  if(!batch||!validate_scene_batch(*batch))return false;
  // RL-NX: One allocation/lease per coarse batch, not per draw; pointees remain stable and immutable.
  std::shared_ptr<const std::vector<gx::SceneDrawData>> owner(std::move(batch));
  const auto* records=owner.get();
  current_frame_packet().sceneLeases.push_back(std::move(owner));
  for (const auto& draw:*records) push_draw_command_direct<gx::render_scene>(gx::SceneDrawRef{&draw});
  return true;
}
template <>
void push_draw_command(const gx::DrawData& data) { // RL-NX (Stage162): pass by const ref
  push_draw_command_direct<gx::render>(data);
}

#ifdef AURORA_ENABLE_RMLUI
template <>
void push_draw_command(const rmlui::DrawData& data) { // RL-NX (Stage162): pass by const ref
  push_draw_command_direct<rmlui::render>(data);
}
#endif

template <>
PipelineRef pipeline_ref(const gx::PipelineConfig& config) {
  return find_pipeline(config, get_render_target_layout(), gx::g_gxState.drawsBlocking);
}

#ifdef AURORA_ENABLE_RMLUI
template <>
PipelineRef pipeline_ref(const rmlui::PipelineConfig& config) {
  return find_pipeline(config);
}
#endif

void finish() {
  ZoneScoped;
  if (!g_recorder.active()) {
    return;
  }
  AURORA_ASSERT(!g_recorder.inOffscreen, "finish called while offscreen rendering is active");
  if (g_recorder.currentRenderPass != UINT32_MAX) {
    auto& frame = current_frame_packet();
    gx::scene::native_scene_frame_end(); // RL-NX: Finish component writes before uniform tail/pass seal.
    frame.uniforms.append_zeroes(gx::MaxUniformSize);
    // RL-NX (Stage173): after the display copy only a clear is left, and the next frame's first pass clears everything again
    // (begin_recording), so this pass would draw nothing that is ever seen.
    auto& last = current_render_passes()[g_recorder.currentRenderPass];
    if (g_xfbIsEfb && !last.hasDraws && !last.has_consumer()) {
      last.discardable = true;
    }
    enqueue_pass(frame, g_recorder.currentRenderPass);
    g_recorder.currentRenderPass = UINT32_MAX;
  }
}

Range push_verts(const uint8_t* data, size_t length, size_t alignment) {
  ZoneScoped;
  if (!check_recording("push_verts")) {
    return {};
  }
  return push(current_frame_packet().verts, data, length, alignment);
}

// RL-NX (Stage140): append_grid has checked room and committed its indices.
// A grid always continues the previous vertex stream with no padding.
uint8_t* append_grid_vertices(size_t length, Range& range) {
  auto& target = current_frame_packet().verts;
  const auto begin = target.size();
  if (target.owned()) target.reserve_extra(length);
  CHECK(begin <= target.capacity() && length <= target.capacity()-begin, "grid vertex overflow");
  target.commit_written(length);
  range = {static_cast<uint32_t>(begin), static_cast<uint32_t>(length)};
  return target.data()+begin;
}

Range push_indices(const uint8_t* data, size_t length, size_t alignment) {
  ZoneScoped;
  if (!check_recording("push_indices")) {
    return {};
  }
  return push(current_frame_packet().indices, data, length, alignment);
}

// RL-NX (Stage106/131): Reserve aligned index staging bytes directly for zero-copy index generation.
uint8_t* reserve_indices(size_t length, size_t alignment, Range& outRange) {
  ZoneScoped;
  if (!check_recording("reserve_indices")) {
    outRange = {};
    return nullptr;
  }
  auto& target = current_frame_packet().indices;
  // RL-NX (Stage131): Non-owned mapped GPU buffer fast path (skips append_zeroes + reserve_extra).
  if (!target.owned()) [[likely]] {
    const size_t begin = target.size();
    const size_t alignedBegin = alignment != 0 ? AURORA_ALIGN(begin, alignment) : begin;
    if (alignedBegin + length > target.capacity()) [[unlikely]] {
      auto& f = current_frame_packet();
      Log.fatal("frame buffer overflow reserving {} index bytes: verts {}/{} indices {}/{} uniforms {}/{} storage {}/{}",
                length, f.verts.size(), f.verts.capacity(), f.indices.size(), f.indices.capacity(), f.uniforms.size(),
                f.uniforms.capacity(), f.storage.size(), f.storage.capacity());
    }
    target.commit_written((alignedBegin - begin) + length);
    outRange = {static_cast<uint32_t>(alignedBegin), static_cast<uint32_t>(length)};
    return target.data() + alignedBegin;
  }
  if (alignment != 0) {
    const size_t begin = target.size();
    const size_t alignedBegin = AURORA_ALIGN(begin, alignment);
    if (alignedBegin > begin) {
      target.append_zeroes(alignedBegin - begin);
    }
  }
  const size_t begin = target.size();
  if (length > 0) {
    target.reserve_extra(length);
    target.commit_written(length);
  }
  outRange = {static_cast<uint32_t>(begin), static_cast<uint32_t>(length)};
  return target.data() + begin;
}

Range push_uniform(const uint8_t* data, size_t length) {
  ZoneScoped;
  if (!check_recording("push_uniform")) {
    return {};
  }
  return push(current_frame_packet().uniforms, data, length, resources().limits.minUniformBufferOffsetAlignment);
}

// RL-NX (Stage131): Reserve before exposing a pointer; fast-path non-owned mapped GPU buffers without reserve_extra/append_zeroes.
bool try_fill_uniform(size_t capacity, UniformFill fill, const void* context, Range& range) {
  if (!g_recorder.active() || !fill || capacity == 0) return false;
  auto& target = current_frame_packet().uniforms;
  const size_t alignment = resources().limits.minUniformBufferOffsetAlignment;
  const size_t begin = target.size();
  const size_t aligned = alignment ? AURORA_ALIGN(begin, alignment) : begin;
  if (aligned < begin || capacity > SIZE_MAX - aligned) return false;
  const size_t padding = aligned - begin;
  if (!target.owned()) [[likely]] {
    // RL-NX: A conservative upper bound may not fit although the old exact-size copy does; leave it untouched.
    if (aligned + capacity > target.capacity()) return false;
    UniformWriter writer{target.data() + aligned, capacity}; // RL-NX: no scratch buffer or growth checks.
    fill(writer, context);
    target.commit_written(padding + writer.size());
    range = {static_cast<uint32_t>(aligned), static_cast<uint32_t>(writer.size())};
    return true;
  }
  target.reserve_extra(padding + capacity);
  if (padding) target.append_zeroes(padding);
  UniformWriter writer{target.data() + aligned, capacity}; // RL-NX: no scratch buffer or growth checks.
  fill(writer, context);
  target.commit_written(writer.size());
  range = {static_cast<uint32_t>(aligned), static_cast<uint32_t>(writer.size())};
  return true;
}

// RL-NX (Stage162): Direct aligned uniform reservation returning mapped GPU pointer (zero callback/double-copy).
uint8_t* reserve_uniform(size_t length, Range& range) noexcept {
  if (!g_recorder.active() || length == 0) return nullptr;
  auto& target = current_frame_packet().uniforms;
  const size_t alignment = resources().limits.minUniformBufferOffsetAlignment;
  const size_t begin = target.size();
  const size_t aligned = alignment ? AURORA_ALIGN(begin, alignment) : begin;
  if (aligned < begin || length > SIZE_MAX - aligned) return nullptr;
  const size_t padding = aligned - begin;
  if (!target.owned()) [[likely]] {
    if (aligned + length > target.capacity()) return nullptr;
    target.commit_written(padding + length);
    range = {static_cast<uint32_t>(aligned), static_cast<uint32_t>(length)};
    return target.data() + aligned;
  }
  target.reserve_extra(padding + length);
  if (padding) target.append_zeroes(padding);
  target.commit_written(length);
  range = {static_cast<uint32_t>(aligned), static_cast<uint32_t>(length)};
  return target.data() + aligned;
}

// RL-NX (Stage162): Fused append_grid reservation (replaces 4 separate cross-TU calls per grid run).
bool try_append_grid(size_t vertBytes, size_t idxBytes, size_t vertNeed, size_t idxNeed,
                     size_t uniformNeed, size_t storageNeed, uint32_t rows,
                     uint8_t*& outVerts, Range& outVertRange, uint16_t*& outIdx, Range& outIdxRange) noexcept {
  if (!g_recorder.active()) return false;
  auto& f = current_frame_packet();
  const auto fits = [](const ByteBuffer& b, size_t n) { return b.owned() || b.size() + n <= b.capacity(); };
  if (!fits(f.verts, vertNeed) || !fits(f.indices, idxNeed) || !fits(f.uniforms, uniformNeed) ||
      !fits(f.storage, storageNeed)) {
    return false;
  }
  auto& idxBuf = f.indices;
  const size_t idxBegin = idxBuf.size();
  if (idxBuf.owned()) {
    idxBuf.reserve_extra(idxBytes);
  } else if (idxBegin + idxBytes > idxBuf.capacity()) {
    return false;
  }
  idxBuf.commit_written(idxBytes);
  outIdxRange = {static_cast<uint32_t>(idxBegin), static_cast<uint32_t>(idxBytes)};
  outIdx = reinterpret_cast<uint16_t*>(idxBuf.data() + idxBegin);

  auto& vtxBuf = f.verts;
  const size_t vtxBegin = vtxBuf.size();
  if (vtxBuf.owned()) vtxBuf.reserve_extra(vertBytes);
  vtxBuf.commit_written(vertBytes);
  outVertRange = {static_cast<uint32_t>(vtxBegin), static_cast<uint32_t>(vertBytes)};
  outVerts = vtxBuf.data() + vtxBegin;

  g_recorder.mergedDrawCallCount += rows;
  return true;
}

Range push_storage(const uint8_t* data, size_t length) {
  ZoneScoped;
  if (!check_recording("push_storage")) {
    return {};
  }
  return push(current_frame_packet().storage, data, length, resources().limits.minStorageBufferOffsetAlignment);
}

// RL-NX (Stage173): room in the storage buffer that the caller fills now and, while storage_open(), later. Null: no room.
uint8_t* reserve_storage(size_t length, Range& out) {
  out = {};
  if (!check_recording("reserve_storage")) return nullptr;
  auto& target = current_frame_packet().storage;
  const size_t begin = target.size(), aligned = AURORA_ALIGN(begin, 16);
  if (target.owned() || aligned + length + 1024u * 1024u > target.capacity()) return nullptr;
  target.commit_written((aligned - begin) + length);
  out = {static_cast<uint32_t>(aligned), static_cast<uint32_t>(length)};
  return target.data() + aligned;
}
bool storage_open(uint32_t offset) noexcept {
  return sStorageCaptured.frame != current_frame_packet().frameId || offset >= sStorageCaptured.end;
}

// RL-NX (Stage148): the matrix pool appends 48-byte rows; the device storage offset alignment
// would waste most of each slot. Shaders address these rows by word, so 16 bytes is enough.
Range push_storage_packed(const uint8_t* data, size_t length) {
  if (!check_recording("push_storage_packed")) {
    return {};
  }
  return push(current_frame_packet().storage, data, length, 16);
}

bool frame_has_room(size_t verts, size_t indices, size_t uniforms, size_t storage) noexcept {
  if (!g_recorder.active()) {
    return true;
  }
  const auto& f = current_frame_packet();
  const auto fits = [](const ByteBuffer& b, size_t n) { return b.owned() || b.size() + n <= b.capacity(); };
  return fits(f.verts, verts) && fits(f.indices, indices) && fits(f.uniforms, uniforms) && fits(f.storage, storage);
}

void note_dropped_draw() noexcept { ++g_droppedDraws; }

Range push_texture_data(const uint8_t* data, u32 bytesPerRow, u32 rowsPerImage) {
  // For CopyBufferToTexture, we need an alignment of 256 per row (see Dawn kTextureBytesPerRowAlignment)
  const auto copyBytesPerRow = AURORA_ALIGN(bytesPerRow, 256);
  const auto range = map(current_frame_packet().textureUpload, copyBytesPerRow * rowsPerImage, 0);
  u8* dst = current_frame_packet().textureUpload.data() + range.offset;
  for (u32 i = 0; i < rowsPerImage; ++i) {
    memcpy(dst, data, bytesPerRow);
    data += bytesPerRow;
    dst += copyBytesPerRow;
  }
  return range;
}

uint32_t align_uniform(uint32_t value) {
  return AURORA_ALIGN(value, detail::resources().limits.minUniformBufferOffsetAlignment);
}

void insert_debug_marker(std::string label) {
#if defined(AURORA_GFX_DEBUG_GROUPS)
  auto& markers = current_frame_packet().debugMarkers;
  const auto idx = markers.size();
  markers.emplace_back(std::move(label));
  push_command(CommandType::DebugMarker, {.debugMarkerIndex = idx});
#endif
}

void push_debug_group(std::string label) {
#if defined(AURORA_GFX_DEBUG_GROUPS)
  g_recorder.debugGroupStack.push_back(std::move(label));
#endif
}
} // namespace aurora::gfx

void push_debug_group(const char* label) {
#ifdef AURORA_GFX_DEBUG_GROUPS
  aurora::gfx::g_recorder.debugGroupStack.emplace_back(label);
#endif
}
void pop_debug_group() {
#ifdef AURORA_GFX_DEBUG_GROUPS
  if (aurora::gfx::g_recorder.debugGroupStack.empty()) {
    aurora::gfx::Log.error("Debug group stack underflowed!");
    return;
  }

  aurora::gfx::g_recorder.debugGroupStack.pop_back();
#endif
}
#ifdef __SWITCH__
#if defined(RL_NX_PCTEST) // RL-NX (Stage173): the counted copies are ARM code
extern "C" void rlnxCopies172(uint64_t* out) { std::memset(out, 0, 6 * sizeof(uint64_t)); }
#else
extern "C" void rlnxCopies172(uint64_t* out) { std::memcpy(out, aurora::gfx::sCopies172, sizeof(aurora::gfx::sCopies172)); }
#endif
#endif
