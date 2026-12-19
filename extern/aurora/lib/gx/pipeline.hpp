#pragma once

#include "../gfx/pipeline_cache.hpp"
#include "gx.hpp"
#include "native_geometry.hpp" // RL-NX: Ready packets lease actual persistent buffers.

namespace aurora::gx {
struct DrawData {
  gfx::PipelineRef pipeline;
  GXBindGroups bindGroups;
  gfx::Range vertRange;
  gfx::Range idxRange;
  // Stage137: two byte offsets, keeping the inline packet footprint unchanged.
  struct { uint32_t offset, material; } uniformRange;
  DrawImmediateData immediateData;
  uint32_t vtxCount;
  uint32_t indexCount;
  uint32_t instanceCount;
  uint32_t dstAlpha;
};

constexpr uint32_t GXPipelineConfigVersion = 15; // RL-NX: Constant schema participates in cached pipeline identity.
struct PipelineConfig {
  uint32_t version = GXPipelineConfigVersion;
  uint32_t msaaSamples = 1; // deprecated
  ShaderConfig shaderConfig;
  GXCompare depthFunc;
  GXCullMode cullMode;
  GXBlendMode blendMode;
  GXBlendFactor blendFacSrc, blendFacDst;
  GXLogicOp blendOp;
  uint32_t dstAlpha;
  uint32_t polygonOffsetBits;
  uint32_t polygonOffsetScaleBits;
  uint32_t polygonOffsetClampBits;
  bool depthCompare, depthUpdate, alphaUpdate, colorUpdate;
};
static_assert(std::has_unique_object_representations_v<PipelineConfig>);

// RL-NX (Stage79): Immutable ready draws carry resource leases; only a leased reference is copied
// into the existing frame payload. No GX state, guest pointers or preparation callbacks.
struct SceneDrawData {
  gfx::PipelineRef pipeline;
  GXBindGroups bindGroups;
  gfx::Range idxRange;
  DrawImmediateData immediateData;
  uint32_t vtxCount, indexCount, instanceCount, dstAlpha;
  std::array<uint32_t,5> constantOffsets, constantSizes; // RL-NX: Exact initialized slice bounds.
  gfx::CompiledPipeline preparedPipeline; // RL-NX: Retain resolved main/alpha pipelines, bypass cache lookup.
  std::shared_ptr<const scene::GeometryVersion> geometry;
  wgpu::BindGroup textureGroup; // RL-NX: Retain the actual binding, not a cache hash that can expire.
};
struct SceneDrawRef { const SceneDrawData* draw; }; // RL-NX: Its frame owns the immutable record.
DrawData scene_draw_compatibility(const SceneDrawData& data) noexcept;
void render_scene(const SceneDrawRef& data, const wgpu::RenderPassEncoder& pass);

struct PipelineOptions {
  DstAlphaMode dstAlphaMode = DstAlphaMode::None;
  bool colorUpdate = false;
  bool alphaUpdate = false;
  bool depthUpdate = false;
};

gfx::CompiledPipeline create_pipeline(const PipelineConfig& config, const gfx::RenderTargetLayout& layout);
// RL-NX: Both renderers resolve the same pipeline and account for compilation skips.
bool resolve_draw_pipeline(const DrawData& data, gfx::CompiledPipeline& pipeline);
void render(const DrawData& data, const wgpu::RenderPassEncoder& pass);

void queue_surface(const u8* dlStart, uint32_t dlSize, bool bigEndian) noexcept;
} // namespace aurora::gx
