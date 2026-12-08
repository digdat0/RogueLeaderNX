// RL-NX (Stage87): Pure explicit-state Hoth material and phase lowering compiler (H1).
// Operates solely on owned HothPhaseInput / HothBucketInput / HothSemanticState.
// Never touches Ctx, mutable guest pointers, or global g_gxState.
#pragma once
#include "scene_types.hpp"

namespace aurora::gx {
struct GXState;
}

namespace rt::native_scene {

// RL-NX (Stage87): Build the rearranged 2x4 scale matrix for optional groups S+10B / S+12C.
Float2x4 build_hoth_scale_matrix_2x4(float scale, float globalScaleAD74, float zeroConst) noexcept;

// RL-NX (Stage87): Build the 2x4 animation matrix (7FD2FBA4) using OLD offsets BEFORE advancing them.
Float2x4 build_hoth_anim_matrix_2x4(float scale8FE8, float scale8FEC, float globalScaleAD74,
                                    float zeroConst, float oldOffsetX, float oldOffsetY) noexcept;

// RL-NX (Stage87): Advance persistent Hoth animation offsets with exact separate float32 ops.
void advance_hoth_anim_offsets(float oldX, float oldY, float deltaMul, float rateX, float rateY,
                               float& outNewX, float& outNewY) noexcept;

// RL-NX (Stage87): Lower Hoth begin (7FCC53E4) + setup (7FD2F96C) into explicit semantic state.
void lower_hoth_begin_and_setup(HothSemanticState& state, const HothPhaseInput& input) noexcept;

// RL-NX (Stage87): Lower one Hoth material bucket (7FCC54E0 -> 7FCC5688 -> shared TEV helpers).
// Returns true if the bucket is active (mode 1..3), false if mode 0 (no-op).
bool lower_hoth_bucket(HothSemanticState& state, const HothPhaseInput& phase,
                       const HothBucketInput& bucket) noexcept;

// RL-NX (Stage87): Lower Hoth end (7FCC54B8 -> phase 0 + 34C0C/333A4 cull restore).
void lower_hoth_end(HothSemanticState& state, uint32_t savedCullMode) noexcept;

// RL-NX (Stage87): Remap Hoth's packed 2x4 XF matrix selectors (3, 5, 7, 9, 11, ...)
// into compact 0..9 aligned texture matrix slots for Aurora GXState::texMtxs[0..9].
struct HothRemappedMatrices {
  std::array<Float2x4, 10> slots{};
  std::array<uint32_t, 10> rawSelectors{};
  uint32_t count = 0;
  std::array<uint32_t, 8> texGenMappedMtx{}; // GX_TEXMTX0 + 3*slot or GX_IDENTITY (60)
};
bool remap_hoth_tex_matrices(const HothSemanticState& state, HothRemappedMatrices& out) noexcept;

} // namespace rt::native_scene
