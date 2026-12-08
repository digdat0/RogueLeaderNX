// RL-NX (Stage78): Immutable semantic material plan shared by native scene jobs and compatibility.
#pragma once
#include "pipeline.hpp"
#include "shader_info.hpp"
#include "native_components.hpp" // RL-NX: Per-component compiled dependency programs.
#include "uber.hpp" // RL-NX: Native specialized/fallback layouts are compiled together.

namespace aurora::gx::scene {
// RL-NX: No GPU handles, mutable caches, guest pointers, or frame allocations are created here.
// Resource binding/version leases and per-view/per-instance constants are separate dependencies.
struct MaterialPlan {
  PipelineConfig pipeline;
  ShaderInfo shader;
};
inline MaterialPlan compile_material(const GXState& state, GXPrimitive primitive, GXVtxFmt format) noexcept {
  MaterialPlan result;
  populate_pipeline_config(result.pipeline, state, primitive, format);
  result.shader = build_shader_info(result.pipeline.shaderConfig);
  return result;
}
// RL-NX (Stage79): Compile once per immutable material version, before publishing any scene jobs.
// Both shader layouts are retained because a specialized pipeline may use the uber fallback.
struct SceneMaterialPlan {
  MaterialPlan material;
  PipelineConfig uberPipeline;
  ConstantLayout specializedConstants, uberConstants;
  ComponentPrograms specializedPrograms, uberPrograms; // RL-NX: No shader/layout parsing in workers.
};
inline SceneMaterialPlan compile_scene_material(const GXState& state, GXPrimitive primitive, GXVtxFmt format) {
  SceneMaterialPlan result;
  result.material = compile_material(state, primitive, format);
  const auto source = build_shader_source(result.material.pipeline.shaderConfig, DstAlphaMode::None);
  result.specializedConstants = constant_layout(source);
  result.uberConstants = scene_uber_constant_layout();
  result.specializedPrograms = compile_component_programs(result.specializedConstants,result.material.pipeline.shaderConfig,result.material.shader);
  result.uberPrograms = compile_component_programs(result.uberConstants,result.material.pipeline.shaderConfig,result.material.shader);
  result.material.pipeline.shaderConfig.sceneConstants = true;
  result.uberPipeline = uber_pipeline_config(result.material.pipeline);
  return result;
}
} // namespace aurora::gx::scene
