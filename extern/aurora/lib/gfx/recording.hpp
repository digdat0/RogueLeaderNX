#pragma once

#include "types.hpp"
#include "../gx/native_constants.hpp" // RL-NX: Explicit batch output reservations.
#include "uniform_writer.hpp" // RL-NX: bounded frame writer.
#include "../imgui.hpp"

#include <cstddef>
#include <memory>
#include <string>

namespace aurora::gfx::detail {

struct FramePacket;

struct RecordedFrame {
  FramePacket* packet;
  size_t frameSlot;
};

void begin_recording(FramePacket& packet, size_t frameSlot);
void prepare_recording();
webgpu::TextureWithSampler xfb_present_source();
ClipRect xfb_present_rect(); // RL-NX (Stage173)
void record_xfb_present(imgui::DrawData drawData, wgpu::BindGroup rmlBindGroup, bool rmlOverlay);
RecordedFrame end_recording();
void shutdown_recording();
void increment_merged_draw_count(unsigned count=1) noexcept;
#ifdef AURORA_GFX_DEKO3D
// RL-NX (Stage133): Register a deduplicated DirectTexSet in the active recording FramePacket (returns 1-based ID).
uint32_t register_direct_tex_set(uint8_t usedMask, const std::array<WGPUTextureView, 8>& views,
                                 const std::array<WGPUSampler, 8>& samplers) noexcept;
#endif

namespace testing {
struct OffscreenCacheStats {
  uint64_t bytes;
  size_t entries;
};
void suppress_render_worker(bool suppress) noexcept;
void seed_offscreen_cache(uint32_t width, uint32_t height, wgpu::TextureFormat colorFormat,
                          wgpu::TextureFormat depthFormat);
OffscreenCacheStats offscreen_cache_stats() noexcept;
bool is_offscreen_cached(uint32_t width, uint32_t height, wgpu::TextureFormat colorFormat,
                         wgpu::TextureFormat depthFormat);
webgpu::TextureWithSampler recorded_present_source(PresentTargetId target);
} // namespace testing

} // namespace aurora::gfx::detail

namespace aurora::gfx::readback {
struct Job;
}

namespace aurora::gx { struct SceneDrawData; } // RL-NX: Leased immutable native packet.
namespace aurora::gx { struct DrawData; } // RL-NX (Stage186)
namespace aurora::gfx {
// RL-NX: Reserve serially on the coordinator; workers only fill these disjoint stable spans.
bool reserve_scene_constants(const gx::scene::ConstantLayout& layout, std::array<Range,5>& ranges, std::array<gx::scene::ConstantSpan,5>& spans);
// RL-NX (Stage81): Atomic preflight for only missing constant blocks and view fog LUTs.
uint64_t scene_recording_id()noexcept;
bool reserve_scene_blocks(std::span<const uint32_t> sizes,std::span<const uint32_t> storageSizes,std::vector<Range>& ranges,std::vector<gx::scene::ConstantSpan>& spans,std::vector<Range>& storageRanges,std::vector<gx::scene::ConstantSpan>& storageSpans);
bool validate_scene_batch(std::span<const gx::SceneDrawData> batch);
bool push_scene_batch(std::unique_ptr<std::vector<gx::SceneDrawData>> batch); // RL-NX: Coordinator transfers ownership once.
struct ColorPassDescriptor {
  const char* label = nullptr;
  wgpu::TextureView colorView;
  wgpu::TextureView resolveView;
  wgpu::TextureFormat colorFormat = wgpu::TextureFormat::Undefined;
  wgpu::TextureView depthStencilView;
  wgpu::TextureFormat depthStencilFormat = wgpu::TextureFormat::Undefined;
  wgpu::Extent3D targetSize;
  uint32_t sampleCount = 1;
  wgpu::LoadOp colorLoadOp = wgpu::LoadOp::Clear;
  wgpu::StoreOp colorStoreOp = wgpu::StoreOp::Store;
  wgpu::Color clearColor{0.f, 0.f, 0.f, 0.f};
  bool hasDepth = false;
  wgpu::LoadOp depthLoadOp = wgpu::LoadOp::Undefined;
  wgpu::StoreOp depthStoreOp = wgpu::StoreOp::Undefined;
  float depthClearValue = 0.f;
  bool hasStencil = false;
  wgpu::LoadOp stencilLoadOp = wgpu::LoadOp::Undefined;
  wgpu::StoreOp stencilStoreOp = wgpu::StoreOp::Undefined;
  uint32_t stencilClearValue = 0;
};

void finish();
void begin_color_pass(const ColorPassDescriptor& desc);
void end_color_pass();
void queue_texture_copy(wgpu::TexelCopyTextureInfo src, wgpu::TexelCopyTextureInfo dst, wgpu::Extent3D size);
void begin_offscreen(uint32_t width, uint32_t height);
void end_offscreen();
bool has_normal_attachment() noexcept;
RenderTargetLayout get_render_target_layout() noexcept;
uint64_t get_render_target_layout_key() noexcept; // RL-NX (Stage122)
namespace tex_palette_conv {
struct ConvRequest;
}
void queue_palette_conv(tex_palette_conv::ConvRequest req);

Range push_verts(const uint8_t* data, size_t length, size_t alignment);
uint8_t* append_grid_vertices(size_t length, Range& range);
template <typename T>
Range push_verts(ArrayRef<T> data, size_t alignment) {
  return push_verts(reinterpret_cast<const uint8_t*>(data.data()), data.size() * sizeof(T), alignment);
}
Range push_indices(const uint8_t* data, size_t length, size_t alignment);
// RL-NX (Stage106): Reserve aligned index staging bytes directly for zero-copy index generation.
uint8_t* reserve_indices(size_t length, size_t alignment, Range& outRange);
template <typename T>
Range push_indices(ArrayRef<T> data, size_t alignment) {
  return push_indices(reinterpret_cast<const uint8_t*>(data.data()), data.size() * sizeof(T), alignment);
}
Range push_uniform(const uint8_t* data, size_t length);
// RL-NX: Synchronously fill a borrowed aligned frame span; callback must not mutate frame storage elsewhere.
using UniformFill = void (*)(UniformWriter&, const void*) noexcept;
bool try_fill_uniform(size_t capacity, UniformFill fill, const void* context, Range& range);
template <typename T>
Range push_uniform(const T& data) {
  return push_uniform(reinterpret_cast<const uint8_t*>(&data), sizeof(T));
}
// RL-NX (Stage162): Direct aligned uniform reservation + fused append_grid helper.
uint8_t* reserve_uniform(size_t length, Range& range) noexcept;
bool try_append_grid(size_t vertBytes, size_t idxBytes, size_t vertNeed, size_t idxNeed,
                     size_t uniformNeed, size_t storageNeed, uint32_t rows,
                     uint8_t*& outVerts, Range& outVertRange, uint16_t*& outIdx, Range& outIdxRange) noexcept;
Range push_storage(const uint8_t* data, size_t length);
// RL-NX (Stage148): storage push at 16-byte alignment (matrix pool rows, read as u32 words).
Range push_storage_packed(const uint8_t* data, size_t length);
uint8_t* reserve_storage(size_t length, Range& out); // RL-NX (Stage173)
bool storage_open(uint32_t offset) noexcept;
template <typename T>
Range push_storage(ArrayRef<T> data) {
  return push_storage(reinterpret_cast<const uint8_t*>(data.data()), data.size() * sizeof(T));
}
template <typename T>
Range push_storage(const T& data) {
  return push_storage(reinterpret_cast<const uint8_t*>(&data), sizeof(T));
}
Range push_texture_data(const uint8_t* data, uint32_t bytesPerRow, uint32_t rowsPerImage);
// Whether the current frame's buffers can still take this much (bytes, alignment included).
// A draw that does not fit is dropped (note_dropped_draw) instead of overflowing the buffers.
bool frame_has_room(size_t verts, size_t indices, size_t uniforms, size_t storage) noexcept;
void note_dropped_draw() noexcept;

template <typename DrawData>
void push_draw_command(const DrawData& data); // RL-NX (Stage162): pass by const ref
template <typename DrawData>
DrawData* get_last_draw_command();
#if defined(RL_NX_PCTEST)
const uint8_t* recorded_bytes(bool storage, uint32_t offset) noexcept; // RL-NX (Stage186): checks only
#endif
gx::DrawData* last_gx_draw(bool indicesAtEnd) noexcept; // RL-NX (Stage186): the last command if it is a GX draw, tile and piece draws included
bool append_tile_part(uint32_t tileRecords, BindGroupRef group, uint32_t texSet, uint32_t first, uint32_t count); // RL-NX (Stage173)
template <typename PipelineConfig>
PipelineRef pipeline_ref(const PipelineConfig& config);

// dstRect: the part of the texture the copy lands in (width 0: the whole texture, which is
// replaced; otherwise the rest of it keeps its contents)
void resolve_pass_into(TextureHandle texture, ClipRect rect, bool clearColor, bool clearAlpha, bool clearDepth,
                       Vec4<float> clearColorValue, float clearDepthValue, GXTexFmt resolveFormat,
                       GXPixelFmt sourceFormat, ClipRect dstRect = {});
void copy_disp(ClipRect rect, bool clearColor, bool clearAlpha, bool clearDepth, Vec4<float> clearColorValue,
               float clearDepthValue, int32_t dstY = 0, uint32_t xfbHeight = 0);
void clear_rect(ClipRect rect, bool clearColor, bool clearAlpha, bool clearDepth, Vec4<float> clearColorValue,
                float clearDepthValue);
uint32_t align_uniform(uint32_t value);
Vec2<uint32_t> get_render_target_size() noexcept;
void set_viewport(const Viewport& viewport) noexcept;
void set_scissor(const ClipRect& scissor) noexcept;
void push_debug_group(std::string label);
void insert_debug_marker(std::string label);

struct ReadbackCapture {
  bool active = false;
  bool offscreen = false;
  uint32_t width = 0;
  uint32_t height = 0;
};
ReadbackCapture readback_capture() noexcept;
bool push_readback_op(std::shared_ptr<readback::Job> job, bool efbSource);
} // namespace aurora::gfx
