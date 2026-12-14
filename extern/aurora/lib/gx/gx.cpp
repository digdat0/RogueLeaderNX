#include "gx.hpp"
#include "prepared_state.hpp" // RL-NX: Stage69 exact FIFO-owned resource reuse.

#include "pipeline.hpp"
#include "texture.hpp"
#include "../dolphin/vi/vi_internal.hpp"
#include "../webgpu/gpu.hpp"
#include "../internal.hpp"
#include "../window.hpp"
#include "../gfx/resources.hpp"
#include "../gfx/frame.hpp" // RL-NX (Stage106): current_frame() for once-per-frame bind group touch.
#include "../gfx/recording.hpp"
#include "../gfx/resource_cache.hpp"
#include "../gfx/texture.hpp"
#include "gx_fmt.hpp"

#include <absl/container/flat_hash_map.h>
#include <tracy/Tracy.hpp>

#include <atomic>
#include <bit>
#include <cfloat>
#include <cmath>
#include <mutex>
#include <utility>

static aurora::Module Log("aurora::gx");

namespace aurora::gx {
using webgpu::g_device;
using webgpu::g_graphicsConfig;

GXState g_gxState{};
wgpu::BindGroup g_emptyTextureBindGroup;

namespace {
wgpu::Sampler sEmptySampler;
wgpu::Texture sEmptyTexture;
wgpu::TextureView sEmptyTextureView;
wgpu::BindGroupLayout sTextureBindGroupLayout;
wgpu::PipelineLayout sPipelineLayout;
wgpu::PipelineLayout sScenePipelineLayout; // RL-NX: Distinct constant binding schema.

std::atomic<int> sPendingViewportPolicy{-1};

template <typename T>
T round_away_from_zero(float value) noexcept {
  return static_cast<T>(value < 0.0f ? std::floor(value) : std::ceil(value));
}

std::pair<f32, f32> polygon_offset_for_cull_mode(const GXState& state, GXCullMode cullMode) noexcept {
  if (cullMode == GX_CULL_FRONT) {
    return {state.backOffset, state.backScale};
  }
  return {state.frontOffset, state.frontScale};
}

wgpu::BlendFactor to_blend_factor(GXBlendFactor fac, bool isDst) {
  switch (fac) {
    DEFAULT_FATAL("invalid blend factor {}", underlying(fac));
  case GX_BL_ZERO:
    return wgpu::BlendFactor::Zero;
  case GX_BL_ONE:
    return wgpu::BlendFactor::One;
  case GX_BL_SRCCLR: // + GX_BL_DSTCLR
    if (isDst) {
      return wgpu::BlendFactor::Src;
    } else {
      return wgpu::BlendFactor::Dst;
    }
  case GX_BL_INVSRCCLR: // + GX_BL_INVDSTCLR
    if (isDst) {
      return wgpu::BlendFactor::OneMinusSrc;
    } else {
      return wgpu::BlendFactor::OneMinusDst;
    }
  case GX_BL_SRCALPHA:
    return wgpu::BlendFactor::SrcAlpha;
  case GX_BL_INVSRCALPHA:
    return wgpu::BlendFactor::OneMinusSrcAlpha;
  case GX_BL_DSTALPHA:
    return wgpu::BlendFactor::DstAlpha;
  case GX_BL_INVDSTALPHA:
    return wgpu::BlendFactor::OneMinusDstAlpha;
  }
}

wgpu::CompareFunction to_compare_function(GXCompare func) {
  switch (func) {
    DEFAULT_FATAL("invalid depth fn {}", underlying(func));
  case GX_NEVER:
    return wgpu::CompareFunction::Never;
  case GX_LESS:
    return UseReversedZ ? wgpu::CompareFunction::Greater : wgpu::CompareFunction::Less;
  case GX_EQUAL:
    return wgpu::CompareFunction::Equal;
  case GX_LEQUAL:
    return UseReversedZ ? wgpu::CompareFunction::GreaterEqual : wgpu::CompareFunction::LessEqual;
  case GX_GREATER:
    return UseReversedZ ? wgpu::CompareFunction::Less : wgpu::CompareFunction::Greater;
  case GX_NEQUAL:
    return wgpu::CompareFunction::NotEqual;
  case GX_GEQUAL:
    return UseReversedZ ? wgpu::CompareFunction::LessEqual : wgpu::CompareFunction::GreaterEqual;
  case GX_ALWAYS:
    return wgpu::CompareFunction::Always;
  }
}

wgpu::BlendState to_blend_state(GXBlendMode mode, GXBlendFactor srcFac, GXBlendFactor dstFac, GXLogicOp op,
                                u32 dstAlpha, bool dualSource) {
  wgpu::BlendComponent colorBlendComponent;
  switch (mode) {
    DEFAULT_FATAL("unsupported blend mode {}", underlying(mode));
  case GX_BM_NONE:
    colorBlendComponent = {
        .operation = wgpu::BlendOperation::Add,
        .srcFactor = wgpu::BlendFactor::One,
        .dstFactor = wgpu::BlendFactor::Zero,
    };
    break;
  case GX_BM_BLEND:
    colorBlendComponent = {
        .operation = wgpu::BlendOperation::Add,
        .srcFactor = to_blend_factor(srcFac, false),
        .dstFactor = to_blend_factor(dstFac, true),
    };
    break;
  case GX_BM_SUBTRACT:
    colorBlendComponent = {
        .operation = wgpu::BlendOperation::ReverseSubtract,
        .srcFactor = wgpu::BlendFactor::One,
        .dstFactor = wgpu::BlendFactor::One,
    };
    break;
  case GX_BM_LOGIC:
    switch (op) {
      DEFAULT_FATAL("unsupported logic op {}", underlying(op));
    case GX_LO_CLEAR:
      colorBlendComponent = {
          .operation = wgpu::BlendOperation::Add,
          .srcFactor = wgpu::BlendFactor::Zero,
          .dstFactor = wgpu::BlendFactor::Zero,
      };
      break;
    case GX_LO_COPY:
      colorBlendComponent = {
          .operation = wgpu::BlendOperation::Add,
          .srcFactor = wgpu::BlendFactor::One,
          .dstFactor = wgpu::BlendFactor::Zero,
      };
      break;
    case GX_LO_NOOP:
      colorBlendComponent = {
          .operation = wgpu::BlendOperation::Add,
          .srcFactor = wgpu::BlendFactor::Zero,
          .dstFactor = wgpu::BlendFactor::One,
      };
      break;
    }
    break;
  }
  if (dualSource) {
    const auto remap = [](wgpu::BlendFactor factor) {
      if (factor == wgpu::BlendFactor::SrcAlpha) {
        return wgpu::BlendFactor::Src1Alpha;
      }
      if (factor == wgpu::BlendFactor::OneMinusSrcAlpha) {
        return wgpu::BlendFactor::OneMinusSrc1Alpha;
      }
      return factor;
    };
    colorBlendComponent.srcFactor = remap(colorBlendComponent.srcFactor);
    colorBlendComponent.dstFactor = remap(colorBlendComponent.dstFactor);
  }
  wgpu::BlendComponent alphaBlendComponent;
  if (dstAlpha != UINT32_MAX) {
    alphaBlendComponent = wgpu::BlendComponent{
        .operation = wgpu::BlendOperation::Add,
        .srcFactor = wgpu::BlendFactor::Constant,
        .dstFactor = wgpu::BlendFactor::Zero,
    };
  } else {
    alphaBlendComponent = colorBlendComponent;
  }
  return {
      .color = colorBlendComponent,
      .alpha = alphaBlendComponent,
  };
}

wgpu::ColorWriteMask to_write_mask(bool colorUpdate, bool alphaUpdate) {
  wgpu::ColorWriteMask writeMask = wgpu::ColorWriteMask::None;
  if (colorUpdate) {
    writeMask |= wgpu::ColorWriteMask::Red | wgpu::ColorWriteMask::Green | wgpu::ColorWriteMask::Blue;
  }
  if (alphaUpdate) {
    writeMask |= wgpu::ColorWriteMask::Alpha;
  }
  return writeMask;
}

wgpu::PrimitiveState to_primitive_state(GXCullMode gx_cullMode) {
  auto cullMode = wgpu::CullMode::None;
  switch (gx_cullMode) {
    DEFAULT_FATAL("unsupported cull mode {}", underlying(gx_cullMode));
  case GX_CULL_FRONT:
    cullMode = wgpu::CullMode::Front;
    break;
  case GX_CULL_BACK:
    cullMode = wgpu::CullMode::Back;
    break;
  case GX_CULL_ALL: // polygon draws are skipped (command_processor.cpp); lines/points draw
  case GX_CULL_NONE:
    break;
  }
  return {
      .topology = wgpu::PrimitiveTopology::TriangleList,
      .stripIndexFormat = wgpu::IndexFormat::Undefined,
      .frontFace = wgpu::FrontFace::CW,
      .cullMode = cullMode,
  };
}
} // namespace

void set_viewport_policy(AuroraViewportPolicy policy) noexcept {
  sPendingViewportPolicy.store(policy, std::memory_order_release);
}

void update() noexcept {
  if (const int pending = sPendingViewportPolicy.exchange(-1, std::memory_order_acq_rel); pending != -1) {
    const auto policy = static_cast<AuroraViewportPolicy>(pending);
    g_gxState.viewportPolicy = policy;
    window::set_frame_buffer_aspect_fit(policy == AURORA_VIEWPORT_FIT);
  }
}

Vec2<uint32_t> logical_fb_size() noexcept {
  return gfx::is_offscreen() ? gfx::get_render_target_size() : vi::configured_fb_size();
}

gfx::Viewport map_logical_viewport(const gfx::Viewport& logicalViewport) noexcept {
  if (g_gxState.viewportPolicy == AURORA_VIEWPORT_NATIVE) {
    return logicalViewport;
  }

  const auto [logicalFbWidth, logicalFbHeight] = logical_fb_size();
  const auto [targetWidth, targetHeight] = gfx::get_render_target_size();
  if (logicalFbWidth == 0 || logicalFbHeight == 0 || targetWidth == 0 || targetHeight == 0) {
    return logicalViewport;
  }

  const float scaleX = static_cast<float>(targetWidth) / static_cast<float>(logicalFbWidth);
  const float scaleY = static_cast<float>(targetHeight) / static_cast<float>(logicalFbHeight);
  return {
      .left = logicalViewport.left * scaleX,
      .top = logicalViewport.top * scaleY,
      .width = logicalViewport.width * scaleX,
      .height = logicalViewport.height * scaleY,
      .znear = logicalViewport.znear,
      .zfar = logicalViewport.zfar,
  };
}

gfx::ClipRect map_logical_scissor(const gfx::ClipRect& logicalScissor) noexcept {
  if (g_gxState.viewportPolicy == AURORA_VIEWPORT_NATIVE) {
    return logicalScissor;
  }

  const auto [logicalFbWidth, logicalFbHeight] = logical_fb_size();
  const auto [targetWidth, targetHeight] = gfx::get_render_target_size();
  if (logicalFbWidth == 0 || logicalFbHeight == 0 || targetWidth == 0 || targetHeight == 0) {
    return logicalScissor;
  }

  const float scaleX = static_cast<float>(targetWidth) / static_cast<float>(logicalFbWidth);
  const float scaleY = static_cast<float>(targetHeight) / static_cast<float>(logicalFbHeight);

  const float left = static_cast<float>(logicalScissor.x) * scaleX;
  const float top = static_cast<float>(logicalScissor.y) * scaleY;
  const float right = static_cast<float>(logicalScissor.x + logicalScissor.width) * scaleX;
  const float bottom = static_cast<float>(logicalScissor.y + logicalScissor.height) * scaleY;

  const auto mappedLeft = std::clamp(static_cast<int32_t>(std::floor(left)), 0, static_cast<int32_t>(targetWidth));
  const auto mappedTop = std::clamp(static_cast<int32_t>(std::floor(top)), 0, static_cast<int32_t>(targetHeight));
  const auto mappedRight =
      std::clamp(static_cast<int32_t>(std::ceil(right)), mappedLeft, static_cast<int32_t>(targetWidth));
  const auto mappedBottom =
      std::clamp(static_cast<int32_t>(std::ceil(bottom)), mappedTop, static_cast<int32_t>(targetHeight));

  return {
      .x = mappedLeft,
      .y = mappedTop,
      .width = mappedRight - mappedLeft,
      .height = mappedBottom - mappedTop,
  };
}

void set_logical_viewport(const gfx::Viewport& viewport) noexcept {
  if (viewport.left != g_gxState.logicalViewport.left || viewport.width != g_gxState.logicalViewport.width ||
      viewport.height != g_gxState.logicalViewport.height || viewport.znear != g_gxState.logicalViewport.znear ||
      viewport.zfar != g_gxState.logicalViewport.zfar) {
    g_gxState.dirty |= DirtyUniform;
  }
  g_gxState.logicalViewport = viewport;
  set_render_viewport(map_logical_viewport(viewport));
}

void set_render_viewport(const gfx::Viewport& viewport) noexcept {
  if (viewport.left != g_gxState.renderViewport.left || viewport.width != g_gxState.renderViewport.width ||
      viewport.height != g_gxState.renderViewport.height) {
    g_gxState.dirty |= DirtyUniform;
  }
  g_gxState.renderViewport = viewport;
  gfx::set_viewport(viewport);
}

void set_logical_scissor(const gfx::ClipRect& scissor) noexcept {
  g_gxState.logicalScissor = scissor;
  set_render_scissor(map_logical_scissor(g_gxState.logicalScissor));
}

void set_render_scissor(const gfx::ClipRect& scissor) noexcept {
  g_gxState.renderScissor = scissor;
  gfx::set_scissor(scissor);
}

const gfx::TextureBind& get_texture(GXTexMapID id) noexcept { return g_gxState.textures[static_cast<size_t>(id)]; }

wgpu::RenderPipeline build_pipeline(const PipelineConfig& config, const gfx::RenderTargetLayout& layout,
                                    const PipelineOptions& options, ArrayRef<wgpu::VertexBufferLayout> vtxBuffers,
                                    wgpu::ShaderModule shader, const char* label) noexcept {
  ZoneScoped;
  const float depthBias = (UseReversedZ ? -1.0f : 1.0f) * std::bit_cast<float>(config.polygonOffsetBits);
  const float depthBiasSlopeScale = (UseReversedZ ? -1.0f : 1.0f) * std::bit_cast<float>(config.polygonOffsetScaleBits);
  const float depthBiasClamp = webgpu::g_hasCoreFeatures ? std::bit_cast<float>(config.polygonOffsetClampBits) : 0.0f;
  const bool writesDepth = config.depthCompare && options.depthUpdate;
  const wgpu::DepthStencilState depthStencil{
      .format = layout.depthStencilFormat,
      .depthWriteEnabled = writesDepth,
      .depthCompare = config.depthCompare ? to_compare_function(config.depthFunc) : wgpu::CompareFunction::Always,
      .depthBias = round_away_from_zero<int32_t>(depthBias),
      .depthBiasSlopeScale = depthBiasSlopeScale,
      .depthBiasClamp = depthBiasClamp,
  };
  const auto blendState = to_blend_state(config.blendMode, config.blendFacSrc, config.blendFacDst, config.blendOp,
                                         config.dstAlpha, options.dstAlphaMode == DstAlphaMode::DualSource);
  std::array<wgpu::ColorTargetState, gfx::MaxColorAttachments> colorTargets{};
  for (uint32_t i = 0; i < layout.colorAttachmentCount; ++i) {
    colorTargets[i] = {
        .format = layout.colorAttachments[i].format,
        .writeMask = layout.colorAttachments[i].semantic == gfx::ColorAttachmentSemantic::Normal && writesDepth
                         ? wgpu::ColorWriteMask::All
                         : wgpu::ColorWriteMask::None,
    };
  }
  colorTargets[gfx::SceneColorAttachmentIndex].blend = &blendState;
  colorTargets[gfx::SceneColorAttachmentIndex].writeMask = to_write_mask(options.colorUpdate, options.alphaUpdate);
  const wgpu::FragmentState fragmentState{
      .module = shader,
      .entryPoint = "fs_main",
      .targetCount = layout.colorAttachmentCount,
      .targets = colorTargets.data(),
  };
  const wgpu::RenderPipelineDescriptor descriptor{
      .label = label,
      .layout = config.shaderConfig.sceneConstants ? sScenePipelineLayout : sPipelineLayout, // RL-NX:
      .vertex =
          {
              .module = shader,
              .entryPoint = "vs_main",
              .bufferCount = static_cast<uint32_t>(vtxBuffers.size()),
              .buffers = vtxBuffers.data(),
          },
      .primitive = to_primitive_state(config.cullMode),
      .depthStencil = layout.depthStencilFormat != wgpu::TextureFormat::Undefined ? &depthStencil : nullptr,
      .multisample = wgpu::MultisampleState{.count = layout.sampleCount},
      .fragment = &fragmentState,
  };
  return g_device.CreateRenderPipeline(&descriptor);
}

// The konst selectors live in TEV_KSEL registers shared by pairs of stages and keep what the
// last draw set, so a stage that reads no KONST input still carries one. In the pipeline key
// that made up to three pipelines of one shader (Rogue Leader: 6,132 cached, 2,123 distinct),
// and a draw whose variant was not built yet was skipped until it was: objects popped in.
void normalize_pipeline_config(PipelineConfig& config) noexcept {
  auto& sc = config.shaderConfig;
  for (u32 i = 0; i < sc.tevStageCount && i < MaxTevStages; ++i) {
    auto& stage = sc.tevStages[i];
    const auto& c = stage.colorPass;
    const auto& a = stage.alphaPass;
    if (c.a != GX_CC_KONST && c.b != GX_CC_KONST && c.c != GX_CC_KONST && c.d != GX_CC_KONST) {
      stage.kcSel = TevStage{}.kcSel;
    }
    if (a.a != GX_CA_KONST && a.b != GX_CA_KONST && a.c != GX_CA_KONST && a.d != GX_CA_KONST) {
      stage.kaSel = TevStage{}.kaSel;
    }
  }
}

// RL-NX (Stage78): Material compilation reads the supplied immutable state exclusively.
void populate_pipeline_config(PipelineConfig& config, const GXState& state, GXPrimitive primitive, GXVtxFmt fmt) noexcept {
  ZoneScoped;

  const auto& vtxFmt = state.vtxFmts[fmt];
  config.shaderConfig = {};
  config.shaderConfig.fogType = state.fog.type;
  config.shaderConfig.fogRangeEnabled = state.fog.rangeEnabled;
  u8 vtxOffset = 0;
  for (int i = GX_VA_PNMTXIDX; i <= GX_VA_TEX7; ++i) {
    const auto attr = static_cast<GXAttr>(i);
    const auto type = state.vtxDesc[i];
    auto& mapping = config.shaderConfig.attrs[i];
    if (type == GX_NONE) {
      mapping = {};
      continue;
    }
    const auto& attrFmt = vtxFmt.attrs[i];
    const auto cnt = comp_cnt_count(attr, attrFmt.cnt);
    const bool nbt3 = attr == GX_VA_NRM && attrFmt.cnt == GX_NRM_NBT3;
    mapping = AttrConfig{
        .attrType = static_cast<u8>(type),
        .cnt = cnt,
        .compType = static_cast<u8>(attrFmt.type),
        .offset = vtxOffset,
        .stride = 0,
        .frac = attrFmt.frac,
        .le = false,
        .nbt3 = nbt3,
    };
    switch (type) {
    case GX_DIRECT: {
      vtxOffset += comp_type_size(attr, attrFmt.type) * cnt;
      break;
    }
    case GX_INDEX8:
      mapping.stride = state.arrays[i].stride;
      mapping.le = state.arrays[i].le;
      vtxOffset += nbt3 ? 3 : 1;
      break;
    case GX_INDEX16:
      mapping.stride = state.arrays[i].stride;
      mapping.le = state.arrays[i].le;
      vtxOffset += nbt3 ? 6 : 2;
      break;
    default:
      Log.fatal("populate_pipeline_config: Invalid vertex type {}", type);
    }
  }
  config.shaderConfig.vtxStride = vtxOffset;
  if (primitive == GX_LINES) {
    config.shaderConfig.lineMode = 1;
  } else if (primitive == GX_LINESTRIP) {
    config.shaderConfig.lineMode = 2;
  } else if (primitive == GX_POINTS) {
    config.shaderConfig.lineMode = 3;
  } else {
    config.shaderConfig.lineMode = 0;
    config.shaderConfig.zFreeze = state.zFreeze;
  }
  config.shaderConfig.tevSwapTable = state.tevSwapTable;
  for (u8 i = 0; i < state.numTevStages; ++i) {
    config.shaderConfig.tevStages[i] = state.tevStages[i];
  }
  config.shaderConfig.tevStageCount = state.numTevStages;
  normalize_pipeline_config(config);
  for (u8 i = 0; i < state.numIndStages; ++i) {
    config.shaderConfig.indStages[i] = state.indStages[i];
  }
  config.shaderConfig.numIndStages = state.numIndStages;
  for (u8 i = 0; i < MaxColorChannels; ++i) {
    const auto& cc = state.colorChannelConfig[i];
    if (cc.lightingEnabled) {
      config.shaderConfig.colorChannels[i] = cc;
    } else {
      // Only matSrc matters when lighting disabled
      config.shaderConfig.colorChannels[i] = {
          .matSrc = cc.matSrc,
      };
    }
  }
  for (u8 i = 0; i < state.numTexGens; ++i) {
    config.shaderConfig.tcgs[i] = state.tcgs[i];
  }
  if (state.alphaCompare) {
    config.shaderConfig.alphaCompare = state.alphaCompare;
  }
  const auto cullMode = config.shaderConfig.lineMode == 0 ? state.cullMode : GX_CULL_NONE;
  const auto [polygonOffset, polygonOffsetScale] = polygon_offset_for_cull_mode(state, cullMode);
  const bool hasAlpha = efb_has_alpha(state.pixelFmt);
  const bool alphaUpdate = hasAlpha && state.alphaUpdate;
  const auto blendFactor = [hasAlpha](GXBlendFactor factor) {
    if (!hasAlpha) {
      if (factor == GX_BL_DSTALPHA) {
        return GX_BL_ONE;
      }
      if (factor == GX_BL_INVDSTALPHA) {
        return GX_BL_ZERO;
      }
    }
    return factor;
  };
  config = {
      .shaderConfig = config.shaderConfig,
      .depthFunc = state.depthFunc,
      .cullMode = cullMode,
      .blendMode = state.blendMode,
      .blendFacSrc = blendFactor(state.blendFacSrc),
      .blendFacDst = blendFactor(state.blendFacDst),
      .blendOp = state.blendOp,
      .dstAlpha = alphaUpdate ? state.dstAlpha : UINT32_MAX,
      .polygonOffsetBits = std::bit_cast<uint32_t>(polygonOffset),
      .polygonOffsetScaleBits = std::bit_cast<uint32_t>(polygonOffsetScale),
      .polygonOffsetClampBits = std::bit_cast<uint32_t>(state.clamp),
      .depthCompare = state.depthCompare,
      .depthUpdate = state.depthUpdate,
      .alphaUpdate = alphaUpdate,
      .colorUpdate = state.colorUpdate,
  };
}

// RL-NX: The compatibility path shares the exact semantic implementation.
void populate_pipeline_config(PipelineConfig& config, GXPrimitive primitive, GXVtxFmt fmt) noexcept {
  populate_pipeline_config(config, g_gxState, primitive, fmt);
}

// RL-NX: Stage69 sampler key lists every input used by TextureBind::get_descriptor.
// No padding/labels/pointers to mutable guest data participate in identity.
namespace {
struct PreparedSamplerKey {
  u32 mode0,mode1,flags,forced,configured;
  bool operator==(const PreparedSamplerKey&) const=default;
};
struct PreparedBindingKey {
  uint64_t generation=0;uintptr_t layout=0;
  std::array<uintptr_t,MaxTextures> views{},samplers{};
  bool operator==(const PreparedBindingKey&) const=default;
};
struct PreparedBindingEntry {
  GXBindGroups groups{};
  uint32_t touchedFrame = UINT32_MAX;
  uint32_t cacheEpoch = 0;
};
rlnx::gxprep::ExactCache<PreparedSamplerKey,wgpu::Sampler,256> sPreparedSamplers; // RL-NX (Stage107): 256-slot 4-way exact cache.
rlnx::gxprep::ExactCache<PreparedBindingKey,PreparedBindingEntry,1024> sPreparedBindings; // RL-NX (Stage107): 1024-slot 4-way exact cache + once-per-frame touch.
WGPUSampler prepared_sampler(const gfx::TextureBind& tex) {
  const PreparedSamplerKey key{tex.texObj.mode0,tex.texObj.mode1,
    u32(tex.ref->isReplacement)|(u32(tex.ref->hasArbitraryMips)<<1),
    gfx::g_forcedAnisotropy.load(std::memory_order_relaxed),webgpu::g_graphicsConfig.textureAnisotropy};
  auto hash=rlnx::gxprep::mix(key.mode0,key.mode1);hash=rlnx::gxprep::mix(hash,key.flags);hash=rlnx::gxprep::mix(hash,key.forced);hash=rlnx::gxprep::mix(hash,key.configured);
  if(auto* cached=sPreparedSamplers.find(key,hash)){rlnx::gxprep::note(4);return cached->Get();}
  auto sampler=gfx::sampler_ref(tex.get_descriptor(uint16_t(key.forced),key.configured));sPreparedSamplers.put(key,hash,sampler);
  rlnx::gxprep::note(5);return sampler.Get();
}
}
// RL-NX (Stage117/121): 4-entry fast MRU (checks only active usedMask slots, skips 144B key fill on hit)
// for build_bind_groups() on Core 0.
struct FastBindMruEntry {
  uint64_t keyHash = 0;
  uint64_t generation = 0;
  uintptr_t layout = 0;
  uint32_t touchedFrame = UINT32_MAX;
  uint32_t cacheEpoch = 0;
  uint32_t usedMask = 0;
  std::array<uintptr_t, MaxTextures> views{};
  std::array<uintptr_t, MaxTextures> samplers{};
  GXBindGroups groups{};
};
FastBindMruEntry sBindMru[4]{};
uint32_t sBindMruNext = 0;
void clear_prepared_resources() noexcept {
  // RL-NX: Frame-local keys cannot survive device/layout/texture teardown or retain old resources.
  sPreparedBindings.clear();sPreparedSamplers.clear();
  for (auto& e : sBindMru) { e.touchedFrame = UINT32_MAX; e.groups = {}; }
}
GXBindGroups build_bind_groups(const ShaderInfo& info) noexcept {
  ZoneScoped;

  const unsigned usedMask = static_cast<unsigned>((info.sampledTextures | info.sampledIndTextures).to_ulong());
  if (usedMask == 0) {
    // Don't bother re-binding anything
    return {};
  }

  // RL-NX (Stage106/117/121): Collect only active texture slots first and probe 4-entry MRU before building full key.
  const bool prepared = true;
  const bool recordStats = rlnxGxPreparedOn() != 0;
  const uintptr_t emptyView = reinterpret_cast<uintptr_t>(sEmptyTextureView.Get());
  const uintptr_t emptySampler = reinterpret_cast<uintptr_t>(sEmptySampler.Get());
  const uint32_t curFrame = gfx::current_frame();
  const uint32_t curEpoch = gfx::bind_group_cache_epoch();
  const uint64_t curGen = texture::current_bind_generation();
  const uintptr_t curLayout = reinterpret_cast<uintptr_t>(sTextureBindGroupLayout.Get());
  std::array<uintptr_t, MaxTextures> activeViews;
  std::array<uintptr_t, MaxTextures> activeSamplers;
  uint64_t keyHash = rlnx::gxprep::mix(curGen ^ (uint64_t(usedMask) << 48), curLayout);
  unsigned m = usedMask;
  while (m != 0) {
    const u32 i = static_cast<u32>(__builtin_ctz(m));
    m &= m - 1u;
    const auto& tex = g_gxState.textures[i];
    if (tex) {
      activeViews[i] = reinterpret_cast<uintptr_t>(tex.ref->sampleTextureView.Get());
      activeSamplers[i] = reinterpret_cast<uintptr_t>(prepared_sampler(tex));
    } else {
      activeViews[i] = emptyView;
      activeSamplers[i] = emptySampler;
    }
    keyHash = rlnx::gxprep::mix(rlnx::gxprep::mix(keyHash, activeViews[i]), activeSamplers[i]);
  }
  for (int k = 0; k < 4; ++k) {
    const auto& e = sBindMru[k];
    if (e.keyHash == keyHash && e.touchedFrame == curFrame && e.cacheEpoch == curEpoch &&
        e.usedMask == usedMask && e.generation == curGen && e.layout == curLayout) {
      bool match = true;
      for (unsigned cm = usedMask; cm != 0; cm &= cm - 1u) {
        const u32 i = static_cast<u32>(__builtin_ctz(cm));
        if (e.views[i] != activeViews[i] || e.samplers[i] != activeSamplers[i]) { match = false; break; }
      }
      if (match) [[likely]] {
        if (recordStats) rlnx::gxprep::note(2);
        return e.groups;
      }
    }
  }
  auto storeMru = [&](const GXBindGroups& groups) {
    auto& dst = sBindMru[sBindMruNext];
    sBindMruNext = (sBindMruNext + 1u) & 3u;
    dst.keyHash = keyHash;
    dst.generation = curGen;
    dst.layout = curLayout;
    dst.touchedFrame = curFrame;
    dst.cacheEpoch = curEpoch;
    dst.usedMask = usedMask;
    for (unsigned cm = usedMask; cm != 0; cm &= cm - 1u) {
      const u32 i = static_cast<u32>(__builtin_ctz(cm));
      dst.views[i] = activeViews[i];
      dst.samplers[i] = activeSamplers[i];
    }
    dst.groups = groups;
  };
  PreparedBindingKey key{};
  key.generation = curGen;
  key.layout = curLayout;
  for (u32 i = 0; i < MaxTextures; ++i) {
    if (usedMask & (1u << i)) {
      key.views[i] = activeViews[i];
      key.samplers[i] = activeSamplers[i];
    } else {
      key.views[i] = emptyView;
      key.samplers[i] = emptySampler;
    }
  }
  if (auto* cached = sPreparedBindings.find(key, keyHash)) {
    if (cached->cacheEpoch == curEpoch && cached->touchedFrame == curFrame) {
      if (recordStats) rlnx::gxprep::note(2);
      storeMru(cached->groups);
      return cached->groups;
    }
    if (gfx::touch_bind_group(cached->groups.textureBindGroup)) {
      cached->touchedFrame = curFrame;
      cached->cacheEpoch = curEpoch;
      if (recordStats) {
        static bool reported = false;
        if (!reported) { reported = true; Log.info("GX PREPARED resources reused: exact binding plan"); }
        rlnx::gxprep::note(2);
      }
      storeMru(cached->groups);
      return cached->groups;
    }
  }
  // RL-NX: Stage69 a prepared hit returns above: no full descriptor construction or hashing.
  std::array<WGPUBindGroupEntry,MaxTextures*2> textureEntries{};
  for(u32 i=0;i<MaxTextures;++i) {
    auto& view=textureEntries[i*2];auto& sampler=textureEntries[i*2+1];
    view.binding=i*2;sampler.binding=i*2+1;
    view.textureView=reinterpret_cast<WGPUTextureView>(key.views[i]);
    sampler.sampler=reinterpret_cast<WGPUSampler>(key.samplers[i]);
  }
  const WGPUBindGroupDescriptor textureBindGroupDescriptor{
      .label = {"GX Texture Bind Group", WGPU_STRLEN},
      .layout = sTextureBindGroupLayout.Get(),
      .entryCount = textureEntries.size(),
      .entries = textureEntries.data(),
  };
  const GXBindGroups result{.textureBindGroup=gfx::bind_group_ref(textureBindGroupDescriptor)};
  if(prepared){sPreparedBindings.put(key,keyHash,PreparedBindingEntry{result, curFrame, curEpoch});if(recordStats)rlnx::gxprep::note(3);}
  storeMru(result);
  return result; // RL-NX: Stage69 misses keep original descriptor/creation path.
}

void initialize() noexcept {
  clear_prepared_resources(); // RL-NX: Stage69.
  {
    std::array<wgpu::BindGroupLayoutEntry, MaxTextures * 2> textureEntries;
    for (u32 i = 0; i < MaxTextures; ++i) {
      textureEntries[i * 2] = {
          .binding = i * 2,
          .visibility = wgpu::ShaderStage::Fragment,
          .texture =
              {
                  .sampleType = wgpu::TextureSampleType::Float,
                  .viewDimension = wgpu::TextureViewDimension::e2D,
              },
      };
      textureEntries[i * 2 + 1] = {
          .binding = i * 2 + 1,
          .visibility = wgpu::ShaderStage::Fragment,
          .sampler = {.type = wgpu::SamplerBindingType::Filtering},
      };
    }
    const wgpu::BindGroupLayoutDescriptor descriptor{
        .label = "GX Texture Bind Group Layout",
        .entryCount = textureEntries.size(),
        .entries = textureEntries.data(),
    };
    sTextureBindGroupLayout = g_device.CreateBindGroupLayout(&descriptor);
  }
  {
    constexpr wgpu::SamplerDescriptor descriptor{.label = "Empty sampler"};
    sEmptySampler = gfx::sampler_ref(descriptor);
  }
  {
    constexpr wgpu::TextureDescriptor descriptor{
        .label = "Empty texture",
        .usage = wgpu::TextureUsage::TextureBinding,
        .size = {1, 1},
        .format = wgpu::TextureFormat::RGBA8Unorm,
    };
    sEmptyTexture = g_device.CreateTexture(&descriptor);
    sEmptyTextureView = sEmptyTexture.CreateView();
  }
  {
    std::array<wgpu::BindGroupEntry, MaxTextures * 2> entries;
    for (u32 i = 0; i < MaxTextures; ++i) {
      entries[i * 2] = {
          .binding = i * 2,
          .textureView = sEmptyTextureView,
      };
      entries[i * 2 + 1] = {
          .binding = i * 2 + 1,
          .sampler = sEmptySampler,
      };
    }
    const wgpu::BindGroupDescriptor desc{
        .label = "GX Empty Texture Bind Group",
        .layout = sTextureBindGroupLayout,
        .entryCount = entries.size(),
        .entries = entries.data(),
    };
    g_emptyTextureBindGroup = g_device.CreateBindGroup(&desc);
  }
  {
    const std::array layouts{
        gfx::detail::resources().staticBindGroupLayout,
        gfx::detail::resources().uniformBindGroupLayout,
        sTextureBindGroupLayout,
    };
    const wgpu::PipelineLayoutDescriptor desc{
        .label = "GX Pipeline Layout",
        .bindGroupLayoutCount = layouts.size(),
        .bindGroupLayouts = layouts.data(),
        .immediateSize = sizeof(DrawImmediateData),
    };
    sPipelineLayout = g_device.CreatePipelineLayout(&desc);
    // RL-NX: Texture/storage slots and immediates are identical; only group 1 changes.
    auto sceneLayouts = layouts;
    sceneLayouts[0] = gfx::detail::resources().sceneGeometryLayout; // RL-NX: Frame fog storage is separate.
    sceneLayouts[1] = gfx::detail::resources().sceneConstantLayout;
    auto sceneDesc = desc;
    sceneDesc.label = "Native scene pipeline layout";
    sceneDesc.bindGroupLayouts = sceneLayouts.data();
    sScenePipelineLayout = g_device.CreatePipelineLayout(&sceneDesc);
  }
}

void shutdown() noexcept {
  clear_prepared_resources(); // RL-NX: Stage69.
  // TODO we should probably store this all in g_state.gx instead
  sScenePipelineLayout = {}; // RL-NX: Drop native layout during device shutdown.
  sPipelineLayout = {};
  sTextureBindGroupLayout = {};
  for (auto& item : g_gxState.textures) {
    item.ref.reset();
  }
  g_gxState.loadedTextures.fill({});
  g_gxState.loadedTluts.fill({});
  texture::shutdown();
}
} // namespace aurora::gx
