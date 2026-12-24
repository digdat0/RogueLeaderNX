#include "gx.hpp"
#include "command_processor.hpp" // RL-NX (Stage161c): fifo::flush_mtx_batch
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
#include "../gfx/encoding.hpp" // RL-NX (Stage133): fallback_direct_tex_set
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
#include <xxhash.h> // RL-NX (Stage171)
#include <utility>
#ifdef AURORA_GFX_DEKO3D
#include "direct.h" // RL-NX (Stage133): aurora_direct_renderer() for BindGroup bypass
#endif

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
#ifdef __SWITCH__
  fifo::flush_mtx_batch(); // RL-NX (Stage161c): flush open matrix batch before pushing SetViewport.
#endif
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
#ifdef __SWITCH__
  fifo::flush_mtx_batch(); // RL-NX (Stage161c): flush open matrix batch before pushing SetScissor.
#endif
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
  // RL-NX (Stage124): Assign scalar fields in-place to eliminate 2.1 KB ShaderConfig self-copy on every call.
  config.depthFunc = state.depthFunc;
  config.cullMode = cullMode;
  config.blendMode = state.blendMode;
  config.blendFacSrc = blendFactor(state.blendFacSrc);
  config.blendFacDst = blendFactor(state.blendFacDst);
  config.blendOp = state.blendOp;
  config.dstAlpha = alphaUpdate ? state.dstAlpha : UINT32_MAX;
  config.polygonOffsetBits = std::bit_cast<uint32_t>(polygonOffset);
  config.polygonOffsetScaleBits = std::bit_cast<uint32_t>(polygonOffsetScale);
  config.polygonOffsetClampBits = std::bit_cast<uint32_t>(state.clamp);
  config.depthCompare = state.depthCompare;
  config.depthUpdate = state.depthUpdate;
  config.alphaUpdate = alphaUpdate;
  config.colorUpdate = state.colorUpdate;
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
rlnx::gxprep::ExactCache<PreparedBindingKey,PreparedBindingEntry,2048> sPreparedBindings; // RL-NX (Stage107/122): 2048-slot 4-way exact cache + once-per-frame touch.
struct SlotSamplerCache {
  u32 mode0 = ~0u, mode1 = ~0u, flags = ~0u, forced = ~0u, configured = ~0u;
  WGPUSampler sampler = nullptr;
};
SlotSamplerCache sLastSlotSampler[MaxTextures][4]{}; // RL-NX (Stage134): 4-way per-slot sampler cache.
uint8_t sLastSlotSamplerNext[MaxTextures]{};
struct LastBindFast {
  uint32_t usedMask = 0;
  uint64_t generation = 0;
  uintptr_t layout = 0;
  uint32_t touchedFrame = UINT32_MAX;
  uint32_t cacheEpoch = 0;
  std::array<uintptr_t, MaxTextures> views{};
  std::array<uintptr_t, MaxTextures> samplers{};
  GXBindGroups groups{};
};
LastBindFast sLastBind{};
WGPUSampler prepared_sampler(u32 slot, const gfx::TextureBind& tex) {
  const auto* r = tex.get_ref();
  const u32 flags = u32(r->isReplacement) | (u32(r->hasArbitraryMips) << 1);
  const u32 forced = gfx::g_forcedAnisotropy.load(std::memory_order_relaxed);
  const u32 configured = webgpu::g_graphicsConfig.textureAnisotropy;
  // RL-NX (Stage125/134): 4-way per-slot sampler cache skips key hash + sPreparedSamplers probe when alternating modes.
  auto& ways = sLastSlotSampler[slot];
  for (int w = 0; w < 4; ++w) {
    const auto& sc = ways[w];
    if (sc.sampler != nullptr && sc.mode0 == tex.texObj.mode0 && sc.mode1 == tex.texObj.mode1 &&
        sc.flags == flags && sc.forced == forced && sc.configured == configured) [[likely]] {
      WGPUSampler res = sc.sampler;
      if (w > 0) std::swap(ways[0], ways[w]); // RL-NX (Stage162): move-to-front so way 0 hits >95%.
      return res;
    }
  }
  const PreparedSamplerKey key{tex.texObj.mode0, tex.texObj.mode1, flags, forced, configured};
  auto hash=rlnx::gxprep::mix(key.mode0,key.mode1);hash=rlnx::gxprep::mix(hash,key.flags);hash=rlnx::gxprep::mix(hash,key.forced);hash=rlnx::gxprep::mix(hash,key.configured);
  WGPUSampler res;
  if(auto* cached=sPreparedSamplers.find(key,hash)){rlnx::gxprep::note(4);res=cached->Get();}
  else {auto sampler=gfx::sampler_ref(tex.get_descriptor(uint16_t(key.forced),key.configured));sPreparedSamplers.put(key,hash,sampler);rlnx::gxprep::note(5);res=sampler.Get();}
  ways[sLastSlotSamplerNext[slot]++ & 3u] = {key.mode0, key.mode1, flags, forced, configured, res};
  return res;
}
}
// RL-NX (Stage117/121/122/129): 1024-slot direct-mapped active-slot cache eliminates Hoth collisions & sPreparedBindings fallback.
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
constexpr size_t kFastBindSlots = 1024;
// RL-NX (Stage166): Compact 16 B hot tag array (16 KB total, 4 tags/cache line) paired with cold sBindMru[1024].
// Removes Stage 164/165 sSingleTexMru/sMultiTexMru/backfillL1 double-loop thrash while keeping probe footprint L1D-friendly.
struct FastBindTag {
  uint64_t keyHash = 0;
  uint32_t touchedFrame = UINT32_MAX;
  uint32_t directTexSetId = 0;
};
FastBindTag sBindTag[kFastBindSlots]{};
FastBindMruEntry sBindMru[kFastBindSlots]{};
void clear_prepared_resources() noexcept {
  // RL-NX: Frame-local keys cannot survive device/layout/texture teardown or retain old resources.
  sPreparedBindings.clear();sPreparedSamplers.clear();
  for (auto& ways : sLastSlotSampler) for (auto& sc : ways) sc = {};
  for (auto& n : sLastSlotSamplerNext) n = 0;
  sLastBind = {};
  for (auto& t : sBindTag) { t.keyHash = 0; t.touchedFrame = UINT32_MAX; t.directTexSetId = 0; }
  for (auto& e : sBindMru) { e.touchedFrame = UINT32_MAX; e.cacheEpoch = 0; e.groups = {}; }
}
GXBindGroups build_bind_groups(const ShaderInfo& info, u8 dirtyMask) noexcept { // RL-NX (Stage155/166): single-pass hot-tag MRU
  ZoneScoped;

  const unsigned usedMask = static_cast<unsigned>((info.sampledTextures | info.sampledIndTextures).to_ulong());
  if (usedMask == 0) {
    // Don't bother re-binding anything
    return {};
  }

  const uint32_t curFrame = gfx::current_frame();
  const uint64_t curGen = texture::current_bind_generation();
#ifdef AURORA_GFX_DEKO3D
  // RL-NX (Stage133): Direct Deko3D GxDraw bypasses wgpu::BindGroup creation, XXH3 hashing,
  // g_bindGroupCacheMutex, find_bind_group_raw, and RetainedPool<Group> completely.
  const bool directTex = aurora_direct_renderer();
#else
  const bool directTex = false;
#endif
  const bool recordStats = rlnxGxPreparedOn() != 0;
#ifdef AURORA_GFX_DEKO3D
  // RL-NX (Stage166): Instant sLastBind fast-return before loading emptyView/curEpoch/curLayout.
  if (directTex && (dirtyMask & usedMask) == 0u &&
      sLastBind.groups.directTexSetId != 0 && sLastBind.touchedFrame == curFrame &&
      sLastBind.usedMask == usedMask && sLastBind.generation == curGen) [[likely]] {
    if (recordStats) rlnx::gxprep::note(2);
    return sLastBind.groups;
  }
#endif
  const bool prepared = true;
  const uintptr_t emptyView = reinterpret_cast<uintptr_t>(sEmptyTextureView.Get());
  const uintptr_t emptySampler = reinterpret_cast<uintptr_t>(sEmptySampler.Get());
  const uint32_t curEpoch = directTex ? 0u : gfx::bind_group_cache_epoch();
  const uintptr_t curLayout = directTex ? 0u : reinterpret_cast<uintptr_t>(sTextureBindGroupLayout.Get());
  std::array<uintptr_t, MaxTextures> activeViews;
  std::array<uintptr_t, MaxTextures> activeSamplers;
  // RL-NX (Stage125/131/133/155/166): Single-pass active-slot collection, sLastBind partial reuse, and keyHash.
  const bool lastHeaderValid = (
#ifdef AURORA_GFX_DEKO3D
      directTex
          ? (sLastBind.groups.directTexSetId != 0 && sLastBind.touchedFrame == curFrame &&
             sLastBind.usedMask == usedMask && sLastBind.generation == curGen)
          :
#endif
          (sLastBind.groups.textureBindGroup != 0 && sLastBind.usedMask == usedMask &&
           sLastBind.generation == curGen && sLastBind.layout == curLayout &&
           (curFrame - sLastBind.touchedFrame) < 60u && sLastBind.cacheEpoch == curEpoch));
  bool sameLast = lastHeaderValid;
  const unsigned refreshMask = lastHeaderValid ? (usedMask & static_cast<unsigned>(dirtyMask)) : usedMask;
  uint64_t keyHash = rlnx::gxprep::mix(curGen ^ (uint64_t(usedMask) << 48), curLayout);
  unsigned m = usedMask;
  while (m != 0) {
    const u32 i = static_cast<u32>(__builtin_ctz(m));
    const unsigned bit = 1u << i;
    m &= m - 1u;
    if ((refreshMask & bit) == 0u) [[likely]] {
      activeViews[i] = sLastBind.views[i];
      activeSamplers[i] = sLastBind.samplers[i];
    } else {
      const auto& tex = g_gxState.textures[i];
      if (const auto* r = tex.get_ref()) {
        activeViews[i] = reinterpret_cast<uintptr_t>(r->sampleTextureView.Get());
        activeSamplers[i] = reinterpret_cast<uintptr_t>(prepared_sampler(i, tex));
      } else {
        activeViews[i] = emptyView;
        activeSamplers[i] = emptySampler;
      }
      if (sameLast && (sLastBind.views[i] != activeViews[i] || sLastBind.samplers[i] != activeSamplers[i])) {
        sameLast = false;
      }
    }
    keyHash = rlnx::gxprep::mix(rlnx::gxprep::mix(keyHash, activeViews[i]), activeSamplers[i]);
  }
  if (sameLast) [[likely]] {
    if (recordStats) rlnx::gxprep::note(2);
    return sLastBind.groups;
  }
  auto updateLast = [&](const GXBindGroups& groups) {
    sLastBind.usedMask = usedMask;
    sLastBind.generation = curGen;
    sLastBind.layout = curLayout;
    sLastBind.touchedFrame = curFrame;
    sLastBind.cacheEpoch = curEpoch;
    for (unsigned cm = usedMask; cm != 0; cm &= cm - 1u) {
      const u32 i = static_cast<u32>(__builtin_ctz(cm));
      sLastBind.views[i] = activeViews[i];
      sLastBind.samplers[i] = activeSamplers[i];
    }
    sLastBind.groups = groups;
  };
  // RL-NX (Stage122/129/132/133/166): O(1) 2-probe hot-tag lookup (only touches cold sBindMru on tag match).
  const size_t baseSlot = (keyHash ^ (keyHash >> 10)) & (kFastBindSlots - 1);
  for (size_t probe = 0; probe < 2; ++probe) {
    const size_t idx = (baseSlot + probe) & (kFastBindSlots - 1);
    const auto& tag = sBindTag[idx];
    if (tag.keyHash != keyHash) continue;
#ifdef AURORA_GFX_DEKO3D
    if (directTex) {
      if (tag.directTexSetId != 0 && tag.touchedFrame == curFrame) [[likely]] {
        const auto& fast = sBindMru[idx];
        if (fast.usedMask == usedMask && fast.generation == curGen) [[likely]] {
          bool match = true;
          for (unsigned cm = usedMask; cm != 0; cm &= cm - 1u) {
            const u32 i = static_cast<u32>(__builtin_ctz(cm));
            if (fast.views[i] != activeViews[i] || fast.samplers[i] != activeSamplers[i]) { match = false; break; }
          }
          if (match) [[likely]] {
            if (recordStats) rlnx::gxprep::note(2);
            const GXBindGroups g{.textureBindGroup = 0, .directTexSetId = tag.directTexSetId};
            updateLast(g);
            return g;
          }
        }
      }
      continue;
    }
#endif
    auto& fast = sBindMru[idx];
    if (fast.usedMask == usedMask && fast.generation == curGen && fast.layout == curLayout && fast.groups.textureBindGroup != 0) {
      bool match = true;
      for (unsigned cm = usedMask; cm != 0; cm &= cm - 1u) {
        const u32 i = static_cast<u32>(__builtin_ctz(cm));
        if (fast.views[i] != activeViews[i] || fast.samplers[i] != activeSamplers[i]) { match = false; break; }
      }
      if (match) [[likely]] {
        if ((curFrame - fast.touchedFrame) < 60u && fast.cacheEpoch == curEpoch) [[likely]] {
          if (recordStats) rlnx::gxprep::note(2);
          updateLast(fast.groups);
          return fast.groups;
        }
        if (gfx::touch_bind_group(fast.groups.textureBindGroup)) {
          fast.touchedFrame = curFrame;
          fast.cacheEpoch = curEpoch;
          sBindTag[idx].touchedFrame = curFrame;
          if (recordStats) rlnx::gxprep::note(2);
          updateLast(fast.groups);
          return fast.groups;
        }
      }
    }
  }
  static u32 sBindEvictFlip = 0;
  const size_t evictIdx = (baseSlot + ((sBindTag[baseSlot].touchedFrame != curFrame && directTex) ? 0u : ((sBindMru[baseSlot].groups.textureBindGroup == 0 && !directTex) ? 0u : (sBindEvictFlip++ & 1u)))) & (kFastBindSlots - 1);
  auto& fast = sBindMru[evictIdx];
  auto storeMru = [&](const GXBindGroups& groups) {
    updateLast(groups);
#ifdef AURORA_GFX_DEKO3D
    sBindTag[evictIdx] = {keyHash, curFrame, groups.directTexSetId};
#else
    sBindTag[evictIdx] = {keyHash, curFrame, 0}; // RL-NX (Stage173): other backends have no direct texture sets
#endif
    fast.keyHash = keyHash;
    fast.generation = curGen;
    fast.layout = curLayout;
    fast.touchedFrame = curFrame;
    fast.cacheEpoch = curEpoch;
    fast.usedMask = usedMask;
    for (unsigned cm = usedMask; cm != 0; cm &= cm - 1u) {
      const u32 i = static_cast<u32>(__builtin_ctz(cm));
      fast.views[i] = activeViews[i];
      fast.samplers[i] = activeSamplers[i];
    }
    fast.groups = groups;
  };
#ifdef AURORA_GFX_DEKO3D
  if (directTex) [[likely]] {
    std::array<WGPUTextureView, 8> views8;
    std::array<WGPUSampler, 8> samplers8;
    for (u32 i = 0; i < MaxTextures; ++i) {
      if (usedMask & (1u << i)) {
        views8[i] = reinterpret_cast<WGPUTextureView>(activeViews[i]);
        samplers8[i] = reinterpret_cast<WGPUSampler>(activeSamplers[i]);
      } else {
        views8[i] = reinterpret_cast<WGPUTextureView>(emptyView);
        samplers8[i] = reinterpret_cast<WGPUSampler>(emptySampler);
      }
    }
    const uint32_t id = gfx::detail::register_direct_tex_set(static_cast<uint8_t>(usedMask), views8, samplers8);
    const GXBindGroups result{.textureBindGroup = 0, .directTexSetId = id};
    storeMru(result);
    return result;
  }
#endif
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
    if (cached->cacheEpoch == curEpoch && (curFrame - cached->touchedFrame) < 60u) {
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

#ifdef AURORA_GFX_DEKO3D
// RL-NX (Stage133): Fallback WebGPU BindGroup builder if a mixed pass falls back from render_native_gx().
// RL-NX (Stage171): its groups live a few frames here, not 240-360 in the shared cache: a group owns its textures, and
// a playing video makes new ones every frame. Render worker only. The full set is compared, the hash only finds it.
struct FallbackGroup {
  ::kd::direct::DirectTexSet set;
  wgpu::BindGroup group;
  uint32_t frame = 0;
};
static absl::flat_hash_map<uint64_t, FallbackGroup> s_fallbackGroups;
static std::atomic<uint32_t> s_fallbackGroupUses{0};
uint32_t take_fallback_group_uses() noexcept { return s_fallbackGroupUses.exchange(0, std::memory_order_relaxed); }
wgpu::BindGroup fallback_bind_group_for_direct(uint32_t id) noexcept {
  const auto* ts = gfx::fallback_direct_tex_set(id);
  if (!ts) return g_emptyTextureBindGroup;
  s_fallbackGroupUses.fetch_add(1, std::memory_order_relaxed);
  const uint32_t frame = gfx::current_frame();
  static uint32_t s_sweptFrame = 0;
  if (s_sweptFrame != frame) {
    s_sweptFrame = frame;
    absl::erase_if(s_fallbackGroups, [frame](const auto& e) { return frame - e.second.frame > 4u; });
  }
  const uint64_t hash = XXH3_64bits(ts->views.data(), sizeof(ts->views)) ^
                        (XXH3_64bits(ts->samplers.data(), sizeof(ts->samplers)) * 0x9E3779B97F4A7C15ull);
  if (const auto it = s_fallbackGroups.find(hash); it != s_fallbackGroups.end() && it->second.set.views == ts->views &&
                                                   it->second.set.samplers == ts->samplers) {
    it->second.frame = frame;
    return it->second.group;
  }
  std::array<WGPUBindGroupEntry, MaxTextures * 2> entries{};
  for (u32 i = 0; i < MaxTextures; ++i) {
    entries[i * 2].binding = i * 2;
    entries[i * 2].textureView = ts->views[i];
    entries[i * 2 + 1].binding = i * 2 + 1;
    entries[i * 2 + 1].sampler = ts->samplers[i];
  }
  const WGPUBindGroupDescriptor desc{
      .label = {"GX Fallback Texture Bind Group", WGPU_STRLEN},
      .layout = sTextureBindGroupLayout.Get(),
      .entryCount = entries.size(),
      .entries = entries.data(),
  };
  auto group = wgpu::BindGroup::Acquire(wgpuDeviceCreateBindGroup(webgpu::g_device.Get(), &desc));
  s_fallbackGroups[hash] = FallbackGroup{*ts, group, frame};
  return group;
}
#endif

void initialize() noexcept {
  clear_prepared_resources(); // RL-NX: Stage69.
#ifdef AURORA_GFX_DEKO3D
  s_fallbackGroups.clear(); // RL-NX (Stage171)
#endif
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
#ifdef AURORA_GFX_DEKO3D
  s_fallbackGroups.clear(); // RL-NX (Stage171)
#endif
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
