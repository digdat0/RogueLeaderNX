#include "pipeline.hpp"

#include "../gfx/encoding.hpp"
#include "../gfx/resources.hpp"
#include "../gfx/pipeline_cache.hpp"
#include "../gfx/resource_cache.hpp"

#include "gx_fmt.hpp"
#include "shader_info.hpp"
#include "uber.hpp"

#include <tracy/Tracy.hpp>

#include <atomic>

namespace aurora::gx {

gfx::CompiledPipeline create_pipeline(const PipelineConfig& config, const gfx::RenderTargetLayout& layout) {
  ZoneScoped;
  const auto hash = xxh3_hash(layout.key, xxh3_hash(config, static_cast<HashType>(gfx::ShaderType::GX)));
  const auto create = [&](const PipelineOptions& options, const char* passName) {
    const auto shader = is_uber_config(config) ? build_uber_shader(config, layout, options.dstAlphaMode)
                                               : build_shader(config.shaderConfig, layout, options.dstAlphaMode);
    const auto label = fmt::format("GX Pipeline {:x} {}", hash, passName);
    return build_pipeline(config, layout, options, {}, shader, label.c_str());
  };

  PipelineOptions options{
      .colorUpdate = config.colorUpdate,
      .alphaUpdate = config.alphaUpdate,
      .depthUpdate = config.depthUpdate,
  };
  gfx::CompiledPipeline pipeline;
  if (config.alphaUpdate && config.dstAlpha != UINT32_MAX && config.dstAlpha != 0) {
    const auto usesSourceAlpha = [](GXBlendFactor factor) {
      return factor == GX_BL_SRCALPHA || factor == GX_BL_INVSRCALPHA;
    };
    const bool needsSourceAlpha = config.colorUpdate && config.blendMode == GX_BM_BLEND &&
                                  (usesSourceAlpha(config.blendFacSrc) || usesSourceAlpha(config.blendFacDst));
    if (!needsSourceAlpha) {
      options.dstAlphaMode = DstAlphaMode::Replace;
    } else if (webgpu::g_dualSourceBlendingSupported && layout.colorAttachmentCount == 1) {
      options.dstAlphaMode = DstAlphaMode::DualSource;
    } else {
      // Write alpha before RGB, no depth write
      auto alpha = options;
      alpha.dstAlphaMode = DstAlphaMode::Replace;
      alpha.colorUpdate = false;
      alpha.depthUpdate = false;
      pipeline.prepass = create(alpha, "alpha");
      if (!pipeline.prepass) {
        return {};
      }
      options.alphaUpdate = false;
    }
  }
  pipeline.main = create(options, "main");
  if (!pipeline.main) {
    return {};
  }
  return pipeline;
}

// RL-NX: Share pipeline resolution and skip accounting with native GX recording.
bool resolve_draw_pipeline(const DrawData& data, gfx::CompiledPipeline& pipeline) {
  if (gfx::get_pipeline(data.pipeline, pipeline)) {
    return true;
  }
  std::atomic_ref{gfx::detail::resources().stats.skippedDraws}.fetch_add(1, std::memory_order_relaxed);
  return false;
}

// RL-NX: This only projects common ready fields for shared pipeline/draw code, never GX state.
DrawData scene_draw_compatibility(const SceneDrawData& data) noexcept {
  return {.pipeline=data.pipeline, .bindGroups=data.bindGroups, .vertRange={}, .idxRange=data.idxRange,
          .uniformRange={}, .immediateData=data.immediateData, .vtxCount=data.vtxCount,
          .indexCount=data.indexCount, .instanceCount=data.instanceCount, .dstAlpha=data.dstAlpha};
}
static void render_prepared(const DrawData& data, const wgpu::RenderPassEncoder& pass, const SceneDrawData* scene) {
  gfx::CompiledPipeline compatibility;
  if (!scene && !resolve_draw_pipeline(data, compatibility)) return;
  const auto& pipeline = scene ? scene->preparedPipeline : compatibility; // RL-NX: Ready native GPU handles.
  const auto& resources = gfx::detail::resources();
  pass.SetImmediates(0, &data.immediateData, sizeof(data.immediateData));
#ifdef __SWITCH__
  const std::array offsets{data.uniformRange.offset, data.uniformRange.material};
#else
  const std::array offsets{data.uniformRange.offset};
#endif
  // RL-NX: Each native dependency slice can be shared across ready draws independently.
  if (scene) pass.SetBindGroup(1, resources.sceneConstantGroup, scene->constantOffsets.size(), scene->constantOffsets.data());
  else pass.SetBindGroup(1, resources.uniformBindGroup, offsets.size(), offsets.data());
  if (scene) {
    // RL-NX (Stage90): Bind persistent asset buffers when present, or the frame ring for transient draws.
    if (scene->geometry) {
      pass.SetBindGroup(0, scene->geometry->storage_group());
      if (data.indexCount) pass.SetIndexBuffer(scene->geometry->index_buffer(), wgpu::IndexFormat::Uint16, data.idxRange.offset, data.idxRange.size);
    } else {
      pass.SetBindGroup(0, resources.sceneTransientGroup);
      if (data.indexCount) pass.SetIndexBuffer(resources.indexBuffer, wgpu::IndexFormat::Uint16, data.idxRange.offset, data.idxRange.size);
    }
    pass.SetBindGroup(2, scene->textureGroup);
  } else {
    pass.SetBindGroup(0, resources.staticBindGroup); // RL-NX: Restore after a mixed native draw.
    if (data.bindGroups.textureBindGroup) {
      pass.SetBindGroup(2, gfx::find_bind_group(data.bindGroups.textureBindGroup));
    }
#ifdef AURORA_GFX_DEKO3D
    else if (data.bindGroups.directTexSetId != 0) {
      // RL-NX (Stage133): Fallback WebGPU path for mixed passes when DirectTexSet was recorded.
      pass.SetBindGroup(2, fallback_bind_group_for_direct(data.bindGroups.directTexSetId));
    }
#endif
    pass.SetIndexBuffer(resources.indexBuffer, wgpu::IndexFormat::Uint16, data.idxRange.offset, data.idxRange.size);
  }
  if (data.dstAlpha != UINT32_MAX) {
    const wgpu::Color color{0.f, 0.f, 0.f, data.dstAlpha / 255.f};
    pass.SetBlendConstant(&color);
  }
  const auto draw = [&] {
    if (data.indexCount == 0) {
      pass.Draw(data.vtxCount, data.instanceCount);
    } else {
      pass.DrawIndexed(data.indexCount, data.instanceCount);
    }
  };
  if (pipeline.prepass) {
    gfx::bind_pipeline(pipeline.prepass, pass);
    draw();
  }
  gfx::bind_pipeline(pipeline.main, pass);
  draw();
  if (scene || !data.immediateData.tileRecords) return;
  // RL-NX (Stage173): the tile draw's other textures (vertRange names them: a tile draw has no vertex data)
  for (uint32_t k = 0; k < data.vertRange.size; ++k) {
    const auto part = gfx::tile_part(data.vertRange.offset + k);
    if (!part.count) continue;
    if (part.bindGroup) pass.SetBindGroup(2, gfx::find_bind_group(part.bindGroup));
#ifdef AURORA_GFX_DEKO3D
    else pass.SetBindGroup(2, fallback_bind_group_for_direct(part.texSet));
#endif
    if (pipeline.prepass) {
      gfx::bind_pipeline(pipeline.prepass, pass);
      pass.DrawIndexed(part.count, 1, part.first);
      gfx::bind_pipeline(pipeline.main, pass);
    }
    pass.DrawIndexed(part.count, 1, part.first);
  }
}

// RL-NX: Both packet kinds retain the same alpha prepass, blend, geometry and draw ordering.
void render(const DrawData& data, const wgpu::RenderPassEncoder& pass) { render_prepared(data,pass,nullptr); }
void render_scene(const SceneDrawRef& reference, const wgpu::RenderPassEncoder& pass) {
  const auto& data = *reference.draw; // RL-NX: Frame owns its lifetime through encoding.
  render_prepared(scene_draw_compatibility(data),pass,&data);
}
} // namespace aurora::gx
