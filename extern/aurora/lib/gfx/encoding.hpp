#pragma once

#include "frame_packet.hpp"

namespace aurora::gx { struct DrawData; struct SceneDrawData; } // RL-NX: native pass draw payload.

namespace aurora::gfx {

bool bind_pipeline(PipelineRef ref, const wgpu::RenderPassEncoder& pass);
void bind_pipeline(const wgpu::RenderPipeline& pipeline, const wgpu::RenderPassEncoder& pass);

namespace clear { struct DrawData; } // RL-NX: EFB clear payload for native passes.

namespace detail {
#ifdef AURORA_GFX_DEKO3D
bool is_gx_draw(const DrawCommand& draw) noexcept; // RL-NX: identify the type-erased GX encoder.
// RL-NX: Native ready packets have their own encoder and compact inline payload.
bool is_scene_draw(const DrawCommand& draw) noexcept;
const gx::SceneDrawData& scene_draw_payload(DrawCommand& draw) noexcept;
const gx::DrawData& gx_draw_payload(DrawCommand& draw) noexcept; // RL-NX: use after is_gx_draw.
bool is_clear_draw(const DrawCommand& draw) noexcept; // RL-NX: identify EFB partial clears.
const clear::DrawData& clear_draw_payload(DrawCommand& draw) noexcept; // RL-NX: use after is_clear_draw.
#endif
void encode_op(wgpu::CommandEncoder& encoder, FramePacket& frame, const FrameOp& op);
}

struct TilePart { uint64_t bindGroup = 0; uint32_t texSet = 0, first = 0, count = 0; }; // RL-NX (Stage173)
TilePart tile_part(uint32_t index) noexcept;
#ifdef AURORA_GFX_DEKO3D
const ::kd::direct::DirectTexSet* fallback_direct_tex_set(uint32_t id) noexcept;
#endif

} // namespace aurora::gfx
