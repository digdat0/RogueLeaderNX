// SFA-NX direct renderer (phase 1, step 1). With the − menu's "Renderer: Direct", Aurora's render
// worker records each render pass and each GX or clear draw straight into the native command list
// of the frame's encoder (one closure per draw, its pipeline, bind groups and index buffer resolved
// once). The WebGPU path it replaces went through Dawn's render pass (labels, usage tracking, heap
// allocations) and five to eight wrapped wgpu calls per draw, each taking the adapter lock and
// looking its objects up again. Replay is the same as the WebGPU path's (kd::draw).
//
// Used from extern/aurora/lib/gfx/encoding.cpp, on the render worker only. A pass with anything
// else in it (custom draws, debug markers) takes the WebGPU path, so both can run in one frame.
#pragma once

#include <cstddef>
#include <memory> // RL-NX: Asset accounting attaches to native allocation lifetime.
#include <array> // RL-NX: Five native constant offsets.
#include <cstdint>
#include <webgpu/webgpu.h>

extern "C" {
void aurora_set_direct_renderer(bool on);
bool aurora_direct_renderer(void);
void aurora_set_native_cache(bool on); // RL-NX: Consecutive native GX object reuse.
bool aurora_native_cache(void); // RL-NX:
}

namespace kd::direct {

// One render pass: colour and optional depth target, and whether each is cleared or loaded.
struct PassDesc {
  WGPUTextureView color = nullptr;
  WGPUTextureView depth = nullptr;
  bool clearColor = false;
  float clearValue[4]{};
  bool clearDepth = false;
  float depthClearValue = 1.f;
  const char* label = "";
};

// RL-NX (Stage133): Frame-owned texture/sampler set for GX draws, bypassing wgpu::BindGroup completely.
struct DirectTexSet {
  uint8_t usedMask = 0;
  std::array<WGPUTextureView, 8> views{};
  std::array<WGPUSampler, 8> samplers{};
};

inline constexpr uint32_t kTexSetChunk = 512; // RL-NX (Stage173): sets per block; blocks never move

// One GX draw as Aurora's gx::render would issue it: the pipeline (plus an optional depth prepass
// pipeline drawn first with the same state), the texture group, the offset of its uniforms in the
// pass's uniform buffer, its index range and immediate data, and the blend constant for destination
// alpha.
struct GxDraw {
  WGPURenderPipeline main = nullptr;
  WGPURenderPipeline prepass = nullptr;
  WGPUBindGroup textures = nullptr;
  uint32_t directTexSetId = 0; // RL-NX (Stage133): 1-based index into PassResources::directTexSets (bypasses WGPUBindGroup).
  bool bindTextures = false; // RL-NX: Explicit replacement, even for a null group.
  uint32_t uniformOffset = 0;
  uint32_t materialOffset = 0;
  WGPUBindGroup storageOverride = nullptr; // RL-NX: Persistent native vertex/array buffers.
  WGPUBuffer indexOverride = nullptr; // RL-NX: Persistent native index buffer.
  bool sceneConstants = false; // RL-NX (Stage79): Native ready packet variant.
  std::array<uint32_t,5> constantOffsets{};
  uint64_t indexOffset = 0;
  const void* immediates = nullptr;
  uint32_t immediateBytes = 0;
  uint32_t vtxCount = 0, indexCount = 0, instanceCount = 1;
  bool blendConstant = false;
  float blendAlpha = 0.f;
};

// A clear drawn as a full-screen triangle (Aurora's clear::render) with its viewport and scissor.
struct ClearDraw {
  WGPURenderPipeline pipeline = nullptr;
  float color[4]{};
  float viewport[6]{};  // x, y, w, h, min depth, max depth
  uint32_t scissor[4]{};
};

// The pass's shared groups: 0 static, 1 uniforms (dynamic offset per draw), 2 the empty texture
// group, and the index buffer.
struct PassResources {
  WGPUBindGroup staticGroup = nullptr;
  WGPUBindGroup sceneTransientGroup = nullptr; // RL-NX (Stage94): Bindings 0:0, 0:1, 0:2 for transient scene draws.
  WGPUBindGroup uniformGroup = nullptr;
  WGPUBindGroup sceneConstantGroup = nullptr; // RL-NX: Same frame storage, distinct schema.
  WGPUBindGroup emptyTextures = nullptr;
  WGPUBuffer indexBuffer = nullptr;
  const std::unique_ptr<DirectTexSet[]>* directTexSets = nullptr; // RL-NX (Stage173): blocks of kTexSetChunk. RL-NX (Stage133): Frame-owned DirectTexSet table.
  uint32_t directTexSetCount = 0;
};

// RL-NX: Owner-only creation boundary; attach before publishing any immutable buffer version.
void retain_buffer_lifetime(WGPUBuffer buffer, std::shared_ptr<const void> lifetime);
void begin_pass(WGPUCommandEncoder encoder, const PassDesc& desc, const PassResources& res);
void set_viewport(float x, float y, float w, float h, float minDepth, float maxDepth);
void set_scissor(uint32_t x, uint32_t y, uint32_t w, uint32_t h);
bool gx_draw(const GxDraw& draw);
// RL-NX (Stage173): the last gx_draw again (one without a prepass) with another texture set and index range. gx_draw returns
// false when it dropped its draw: no part may follow then.
void gx_part(uint32_t directTexSetId, uint32_t firstIndex, uint32_t indexCount);
void clear_draw(const ClearDraw& draw);
void end_pass();
void end_frame(); // RL-NX (Stage132): Flush per-frame pipe/tex/buf caches after queue submit replay.

}  // namespace kd::direct
