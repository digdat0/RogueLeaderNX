#pragma once

#include "gx.hpp"
#include "native_constants.hpp" // RL-NX (Stage79): Explicit split output spans.

// RL-NX (Stage78): Native batches own their output span; serializers never allocate frame storage.
namespace aurora::gfx { class UniformWriter; }
namespace aurora::gx {
ShaderInfo build_shader_info(const ShaderConfig& config) noexcept;
void validate_shader_config(const ShaderConfig& config, const ShaderInfo& info, u32 numTexGens) noexcept;
gfx::Range build_uniform(const ShaderInfo& info, u32& materialOffset, bool mtxOnly = false) noexcept; // RL-NX (Stage154)
// RL-NX (Stage156/156c): Owner-only matrix pool helpers for O(1) multi-tile draw batching in append_grid().
bool pool_capture_header_224(u8 out224[224], u32 slot, u32& outSlotWord) noexcept;
u32 pool_push_single_mtx(u32 slot) noexcept;
const u32* pool_words_last() noexcept; // RL-NX (Stage186)
const u32* pool_words_now() noexcept;  // RL-NX (Stage186)
// RL-NX: Worker-safe explicit-state serializers. Resolved texture leases must remain immutable/alive.
void write_uniform(gfx::UniformWriter& writer, const GXState& state, const ShaderInfo& info) noexcept;
void write_uber_uniform(gfx::UniformWriter& writer, const GXState& state, const ShaderConfig& config, const ShaderInfo& info) noexcept;
// RL-NX: Resource-owner capture removes mutable TextureRef reads from all native worker serializers.
std::array<Vec4<f32>, MaxTextures> capture_scene_texture_constants(const GXState& state, const ShaderInfo& info) noexcept;
// RL-NX: Native plans reserve/share these five slices independently; no frame allocator on workers.
void write_scene_constants(const scene::ConstantLayout& layout, std::array<scene::ConstantSpan, scene::ConstantBlockCount> spans, const GXState& state, const ShaderConfig& config, const ShaderInfo& info, const std::array<Vec4<f32>, MaxTextures>& textureValues, bool uber) noexcept;
u8 color_channel(GXChannelID id) noexcept;
}; // namespace aurora::gx
