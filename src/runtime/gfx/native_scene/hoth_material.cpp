// RL-NX (Stage87): Pure explicit-state Hoth material and phase lowering compiler (H1).
// Verified directly against generated reference bodies in code_037/038/056/057/058.
#include "hoth_material.hpp"
#include <algorithm>
#include <cstring>

namespace rt::native_scene {
namespace {

struct MatRecord {
  uint32_t stages = 0;      // +0x00
  uint32_t texgens = 0;     // +0x04
  uint32_t extra = 0;       // +0x08
  uint32_t deferredCoord = 0xFFFFFFFFu; // +0x0C
  uint32_t deferredType = 0;  // +0x10
  uint32_t deferredStage = 0; // +0x14
  uint32_t deferredMap = 0;   // +0x18
  uint32_t deferredSrc = 0;   // +0x1C
};

void store_tex_matrix(HothSemanticState& s, uint32_t rawSelector, const Float2x4& mtx) noexcept {
  for (auto& e : s.loadedTexMatrices) {
    if (e.rawSelector == rawSelector) {
      e.matrix = mtx;
      return;
    }
  }
  s.loadedTexMatrices.push_back({rawSelector, mtx});
}

void set_tev_order(HothSemanticState& s, uint32_t stage, uint32_t coord, uint32_t map, uint32_t color) noexcept {
  if (stage >= 16) return;
  s.tevStages[stage].texCoord = static_cast<uint8_t>(coord & 0xFFu);
  s.tevStages[stage].texMap = static_cast<uint8_t>(map & 0xFFu);
  s.tevStages[stage].channel = static_cast<uint8_t>(color & 0xFFu);
}

void set_tev_color_in(HothSemanticState& s, uint32_t stage, uint32_t a, uint32_t b, uint32_t c, uint32_t d) noexcept {
  if (stage >= 16) return;
  s.tevStages[stage].colorIn = {uint8_t(a), uint8_t(b), uint8_t(c), uint8_t(d)};
}

void set_tev_alpha_in(HothSemanticState& s, uint32_t stage, uint32_t a, uint32_t b, uint32_t c, uint32_t d) noexcept {
  if (stage >= 16) return;
  s.tevStages[stage].alphaIn = {uint8_t(a), uint8_t(b), uint8_t(c), uint8_t(d)};
}

void set_tev_color_op(HothSemanticState& s, uint32_t stage, uint32_t op, uint32_t bias, uint32_t scale,
                      uint32_t clamp, uint32_t outReg) noexcept {
  if (stage >= 16) return;
  auto& st = s.tevStages[stage];
  st.colorOp = uint8_t(op);
  st.colorBias = uint8_t(bias);
  st.colorScale = uint8_t(scale);
  st.colorClamp = uint8_t(clamp);
  st.colorOutReg = uint8_t(outReg);
}

void set_tev_alpha_op(HothSemanticState& s, uint32_t stage, uint32_t op, uint32_t bias, uint32_t scale,
                      uint32_t clamp, uint32_t outReg) noexcept {
  if (stage >= 16) return;
  auto& st = s.tevStages[stage];
  st.alphaOp = uint8_t(op);
  st.alphaBias = uint8_t(bias);
  st.alphaScale = uint8_t(scale);
  st.alphaClamp = uint8_t(clamp);
  st.alphaOutReg = uint8_t(outReg);
}

void set_tex_coord_gen(HothSemanticState& s, uint32_t coord, uint32_t type, uint32_t src,
                       uint32_t rawMtx, uint32_t normalize, uint32_t postMtx) noexcept {
  if (coord >= 8) return;
  s.texGens[coord] = HothTexGenDesc{uint8_t(type), uint8_t(src), rawMtx, uint8_t(normalize), uint8_t(postMtx)};
}

void set_alpha_compare(HothSemanticState& s, uint32_t c0, uint32_t r0, uint32_t op, uint32_t c1, uint32_t r1) noexcept {
  s.alphaComp0 = uint8_t(c0);
  s.alphaRef0 = uint8_t(r0);
  s.alphaOp = uint8_t(op);
  s.alphaComp1 = uint8_t(c1);
  s.alphaRef1 = uint8_t(r1);
}

// 7FD34C3C: shared stage-history reset
void apply_shared_reset(HothSemanticState& s, bool forceAll) noexcept {
  const uint32_t count = forceAll ? 16u : uint32_t(s.prevTevStageCount);
  const uint32_t bound = std::min(count, 16u);
  for (uint32_t i = 0; i < bound; ++i) {
    if (s.histSwap[i] != 0 || forceAll) {
      s.tevStages[i].rasSwap = 0;
      s.tevStages[i].texSwap = 0;
      s.histSwap[i] = 0;
    }
    if (s.histKAlpha[i] != 0) {
      s.tevStages[i].kAlphaSel = 0;
      s.histKAlpha[i] = 0;
    }
    if (s.histColorOp[i] != 0 || forceAll) {
      set_tev_color_op(s, i, 0, 0, 0, 1, 0);
      s.histColorOp[i] = 0;
    }
    if (s.histAlphaOp[i] != 0 || forceAll) {
      set_tev_alpha_op(s, i, 0, 0, 0, 1, 0);
      s.histAlphaOp[i] = 0;
    }
  }
  if (s.deferredGlobal620D != 0 || forceAll) {
    s.zCompLocBeforeTex = true;
    set_alpha_compare(s, 7, 0, 0, 7, 0);
    s.deferredGlobal620D = 0;
  }
}

// 7FD2A980: allocate/override texgen index
uint32_t alloc_texgen_2A980(HothSemanticState& s, MatRecord& rec, uint32_t type, uint32_t src,
                            uint32_t rawMtx, uint32_t normalize, uint32_t postMtx) noexcept {
  uint32_t idx;
  if (rec.deferredCoord != 0xFFFFFFFFu) {
    idx = rec.deferredCoord;
    rec.deferredCoord = rec.texgens;
  } else {
    idx = rec.texgens;
  }
  set_tex_coord_gen(s, idx, type, src, rawMtx, normalize, postMtx);
  rec.texgens += 1;
  return idx;
}

// 7FD301A8: optional stage group (when r7 != 0)
void apply_301A8(HothSemanticState& s, MatRecord& rec, uint32_t r4Flag, uint32_t r5Flag) noexcept {
  const uint32_t coord = rec.texgens;
  const uint32_t stage = rec.stages;
  set_tex_coord_gen(s, coord, 1, 0, 5, 0, 0x7D);
  if ((r4Flag & 0xFFu) != 0) {
    set_tev_order(s, stage, coord, 5, 2);
    set_tev_color_in(s, stage, 8, 12, 11, 15);
    set_tev_color_op(s, stage, 0, 0, 0, 1, 1);
    if (stage < 16) s.histColorOp[stage] = 1;
    set_tev_alpha_in(s, stage, 7, 7, 7, 0);
    if ((r5Flag & 0xFFu) != 0) {
      const uint32_t st1 = stage + 1;
      rec.stages += 1;
      set_tev_order(s, st1, 0xFF, 0xFF, 0xFF);
      set_tev_color_in(s, st1, 15, 6, 2, 15);
      set_tev_color_op(s, st1, 0, 0, 0, 1, 3);
      if (st1 < 16) s.histColorOp[st1] = 1;
      set_tev_alpha_in(s, st1, 7, 7, 7, 0);
    }
  } else {
    set_tev_order(s, stage, coord, 5, 0xFF);
    const uint32_t bArg = ((r5Flag & 0xFFu) != 0) ? 6u : 12u;
    set_tev_color_in(s, stage, 15, bArg, 8, 15);
    const uint32_t outReg = ((r5Flag & 0xFFu) != 0) ? 3u : 1u;
    set_tev_color_op(s, stage, 0, 0, 0, 1, outReg);
    if (stage < 16) s.histColorOp[stage] = 1;
    set_tev_alpha_in(s, stage, 7, 7, 7, 0);
  }
  rec.stages += 1;
  rec.texgens += 1;
}

// 7FD30590: animated texture stage (when S+150 != 0)
void apply_30590(HothSemanticState& s, MatRecord& rec) noexcept {
  const uint32_t coord = rec.texgens;
  const uint32_t stage = rec.stages;
  set_tex_coord_gen(s, coord, 1, 0, 7, 0, 0x7D);
  set_tev_order(s, stage, coord, 6, 0);
  set_tev_color_in(s, stage, 10, 15, 8, 15);
  set_tev_alpha_in(s, stage, 7, 7, 7, 0);
  rec.stages += 1;
  rec.texgens += 1;
}

// 7FD30644: shadow/bump 3-stage group (when effective r6 != 0)
void apply_30644(HothSemanticState& s, const HothPhaseInput& phase, MatRecord& rec) noexcept {
  const uint32_t st0 = rec.stages;
  const uint32_t st1 = st0 + 1;
  const uint32_t st2 = st0 + 2;
  const uint32_t tc0 = rec.texgens;
  const uint32_t tc1 = tc0 + 1;
  // 7FD2DB6C: returns 7 if byte 80096191 != 0 && word 8009619C == 1, else 800961B0.
  const uint32_t lightSel = (phase.global6191 != 0 && phase.global619C == 1) ? 7u : phase.specialLightIndex;
  const uint32_t bumpType = lightSel + 2u; // GX_TG_BUMP0 + lightSel
  const uint32_t bumpSrc = tc0 + 12u;      // GX_TG_TEXCOORD0 + tc0

  set_tex_coord_gen(s, tc0, 1, 0, 3, 0, 0x7D);
  rec.deferredCoord = tc1;
  rec.deferredType = bumpType;
  rec.deferredSrc = bumpSrc;
  rec.deferredStage = st1;
  rec.deferredMap = 4;

  set_tev_order(s, st0, tc0, 4, 0xFF);
  set_tev_order(s, st1, tc1, 4, 0xFF);
  set_tev_order(s, st2, 0xFF, 0xFF, 2);

  set_tev_color_in(s, st0, 15, 8, 0, 0);
  set_tev_color_op(s, st0, 0, 0, 0, 0, 1);
  if (st0 < 16) s.histColorOp[st0] = 1;

  set_tev_color_in(s, st1, 15, 8, 0, 2);
  set_tev_color_op(s, st1, 1, 0, 0, 1, 1);
  if (st1 < 16) s.histColorOp[st1] = 1;

  set_tev_color_in(s, st2, 0, 2, 11, 15);

  set_tev_alpha_in(s, st0, 7, 7, 7, 0);
  set_tev_alpha_in(s, st1, 7, 7, 7, 0);
  set_tev_alpha_in(s, st2, 7, 7, 7, 0);

  rec.stages += 3;
  rec.texgens += 2;
}

// 7FD2D34C: fog/dither overlay stage(s) when renderStateMode selects it
void apply_2D34C(HothSemanticState& s, const HothPhaseInput& phase, MatRecord& rec) noexcept {
  const uint32_t st0 = rec.stages;
  const uint32_t st1 = st0 + 1;
  const uint32_t map = rec.extra; // 7
  const bool b6 = (phase.renderStateByte6 != 0);
  const uint32_t postMtx0 = b6 ? 0x5Eu : 0x5Bu;
  const uint32_t postMtx1 = b6 ? 0x5Bu : 0x5Eu;
  const uint32_t ksel0 = b6 ? 0x0Fu : 0x0Eu;
  const uint32_t ksel1 = b6 ? 0x0Eu : 0x0Fu;

  const uint32_t tc0 = alloc_texgen_2A980(s, rec, 0, 0, 0, 0, postMtx0);
  set_tev_order(s, st0, tc0, map, 0xFF);
  if (st0 < 16) s.tevStages[st0].kColorSel = uint8_t(ksel0);
  set_tev_color_in(s, st0, 0, 14, 8, 15);
  set_tev_alpha_in(s, st0, 7, 7, 7, 0);
  rec.stages += 1;
  rec.extra += 1;

  if (phase.renderStateByte4 != 0) {
    const uint32_t tc1 = alloc_texgen_2A980(s, rec, 0, 0, 0, 0, postMtx1);
    set_tev_order(s, st1, tc1, map, 0xFF);
    if (st1 < 16) s.tevStages[st1].kColorSel = uint8_t(ksel1);
    set_tev_color_in(s, st1, 0, 14, 8, 15);
    set_tev_alpha_in(s, st1, 7, 7, 7, 0);
    rec.stages += 1;
  }
}

// 7FD303AC: tail raster + optional 30590/30644/2D34C
void apply_303AC(HothSemanticState& s, const HothPhaseInput& phase, MatRecord& rec,
                 uint32_t arg4S150, uint32_t arg5EffR6) noexcept {
  if ((arg4S150 & 0xFFu) != 0) {
    apply_30590(s, rec);
  } else {
    const uint32_t st = rec.stages;
    set_tev_order(s, st, 0xFF, 0xFF, 0);
    set_tev_color_in(s, st, 15, 15, 15, 10);
    set_tev_alpha_in(s, st, 7, 7, 7, 0);
    rec.stages += 1;
  }

  {
    const uint32_t st = rec.stages;
    set_tev_order(s, st, 0xFF, 0xFF, 5);
    set_tev_color_in(s, st, 15, 11, 0, 10);
    set_tev_alpha_in(s, st, 7, 7, 7, 0);
    rec.stages += 1;
  }

  if ((arg5EffR6 & 0xFFu) != 0) {
    apply_30644(s, phase, rec);
  }

  {
    const uint32_t st = rec.stages;
    set_tev_order(s, st, 0xFF, 0xFF, 0xFF);
    set_tev_color_in(s, st, 15, 6, 0, 15);
    set_tev_alpha_in(s, st, 7, 7, 7, 0);
    rec.stages += 1;
  }

  bool do2D34C = false;
  if (phase.renderStateMode == 1) {
    do2D34C = (phase.renderStateFloatAC > phase.globalZeroAD70);
  } else if (phase.renderStateMode == 2) {
    do2D34C = true;
  }
  if (do2D34C) {
    rec.extra = 7;
    apply_2D34C(s, phase, rec);
  }
}

// 7FD2A9E8: finalize deferred texgen/order + commit stage/texgen counts
void apply_2A9E8(HothSemanticState& s, const MatRecord& rec) noexcept {
  if (rec.deferredCoord != 0xFFFFFFFFu) {
    set_tex_coord_gen(s, rec.deferredCoord, rec.deferredType, rec.deferredSrc, 0x3C, 0, 0x7D);
    set_tev_order(s, rec.deferredStage, rec.deferredCoord, rec.deferredMap, 0);
  }
  s.numTevStages = static_cast<uint8_t>(rec.stages & 0xFFu);
  s.numTexGens = static_cast<uint8_t>(rec.texgens & 0xFFu);
  s.prevTevStageCount = s.numTevStages;
}

// 7FCC5908 / 7FCC59B4
void apply_5908(HothSemanticState& s, uint32_t selector84, uint32_t bucketFlags) noexcept {
  const uint32_t nibble0 = (bucketFlags >> 4) & 0xFu;
  if (selector84 == nibble0) {
    set_tev_alpha_in(s, 1, 6, 7, 1, 7);
  } else {
    set_tev_alpha_in(s, 1, 7, 7, 7, 1);
  }
  if (s.alphaMode10A == 0) {
    set_alpha_compare(s, 6, 0x80, 0, 7, 0);
    s.zCompLocBeforeTex = false;
    s.deferredGlobal620D = 1;
    s.alphaMode10A = 1;
  }
}

void apply_59B4(HothSemanticState& s) noexcept {
  if (s.alphaMode10A != 0) {
    set_alpha_compare(s, 7, 0, 0, 7, 0);
    s.zCompLocBeforeTex = true;
    s.alphaMode10A = 0;
    // RL-NX (Stage82/83): Deliberately does NOT clear deferredGlobal620D!
  }
}

void apply_582C(HothSemanticState& s, uint32_t stage, uint32_t selector) noexcept {
  if (stage >= 4) return;
  if (s.cacheTexGenF4[stage] == selector) return;
  const uint32_t rawMtx = ((selector << 1) & 0xFFFFFFFEu) + 9u;
  set_tex_coord_gen(s, stage, 1, 0, rawMtx, 0, 0x7D);
  s.cacheTexGenF4[stage] = selector;
}

void apply_589C(HothSemanticState& s, uint32_t stage, uint32_t texIndex) noexcept {
  if (stage >= 3) return;
  const int32_t cached = int32_t(int8_t(s.cacheTexF0[stage]));
  if (cached == int32_t(texIndex)) return;
  if (stage + 1 < 8) {
    s.boundTexStage[stage + 1] = static_cast<uint16_t>(texIndex & 0xFFFFu);
  }
  s.cacheTexF0[stage] = static_cast<uint8_t>(texIndex & 0xFFu);
}

} // namespace

Float2x4 build_hoth_scale_matrix_2x4(float scale, float globalScaleAD74, float zeroConst) noexcept {
  const float diag = scale * globalScaleAD74;
  // 7FC8FEC4 builds diagonal (diag, diag, diag), then 7FD2F96C rearranges:
  // [0]=diag, [1]=zero, [2]=diag (from +4? wait: +4 was 0, +14 was diag -> copied to +18, +14 set to 0)
  // Exact 7FD2FA78..FA9C sequence on 3x4 at r1+18:
  //   After 7FC8FEC4(diag): [0]=diag, [1]=0, [2]=0, [3]=0, [4]=0, [5]=diag, [6]=0, [7]=0, [8]=0, [9]=0, [10]=diag, [11]=0
  //   [2] = [1] (0), [6] = [5] (diag), [5] = zero, [1] = zero
  //   2x4 row0 = {diag, 0, 0, 0}, row1 = {0, 0, diag, 0} -> maps (x, z) to (u, v)!
  Float2x4 out{};
  out.m = {diag, zeroConst, zeroConst, zeroConst,
           zeroConst, zeroConst, diag, zeroConst};
  return out;
}

Float2x4 build_hoth_anim_matrix_2x4(float scale8FE8, float scale8FEC, float globalScaleAD74,
                                    float zeroConst, float oldOffsetX, float oldOffsetY) noexcept {
  // Exact 7FD2FBA4 sequence (distinct float32 products):
  const float f0 = scale8FE8 * scale8FEC;
  const float sx = scale8FE8 * globalScaleAD74;
  const float sy = f0 * globalScaleAD74;
  // 7FC8FE8C(sx, sy, zero) -> row0={sx, 0, 0, 0}, row1={0, sy, 0, 0}
  // Then [2]=[1](0), [6]=[5](sy), [3]=oldOffsetX, [7]=oldOffsetY, [5]=zero, [1]=zero.
  Float2x4 out{};
  out.m = {sx, zeroConst, zeroConst, oldOffsetX,
           zeroConst, zeroConst, sy, oldOffsetY};
  return out;
}

void advance_hoth_anim_offsets(float oldX, float oldY, float deltaMul, float rateX, float rateY,
                               float& outNewX, float& outNewY) noexcept {
  // Exact 7FD2FB78..FB90: two separate float32 products then two separate float32 subtractions.
  const float dx = deltaMul * rateX;
  const float dy = deltaMul * rateY;
  outNewX = oldX - dx;
  outNewY = oldY - dy;
}

void lower_hoth_begin_and_setup(HothSemanticState& state, const HothPhaseInput& input) noexcept {
  // 1. Begin 7FCC53E4 selects texture phase 1 before 7FD2F96C.
  state.texturePhase = 1;
  state.lights = input.lights;
  state.animOffsetNewX = input.animOffsetOldX;
  state.animOffsetNewY = input.animOffsetOldY;
  state.animOffsetsAdvanced = false;
  state.slot7LightFlagCleared = false;

  // 2. Setup 7FD2F96C: 34A78 -> 34C3C(0) -> 2A270 -> 2F168 -> 2A2A8(2,0,1)
  if (input.renderContextDirty) {
    state.prevTevStageCount = 16;
    apply_shared_reset(state, true);
    state.chanMat[0] = input.contextColor5D;
    state.chanMat[1] = input.contextColor5D;
    state.chanCtrl[2] = HothChanCtrlDesc{false, 0, 0, 0, 0, 2};
    // TEV color 2 (RGB only via 2CAA0) and TEV color 3 (RGBA via 2CB18 + gameDither override)
    state.tevColors[2].r = input.renderStateColor74.r;
    state.tevColors[2].g = input.renderStateColor74.g;
    state.tevColors[2].b = input.renderStateColor74.b;
    const uint8_t ditherAlpha = input.gameDitherEnabled ? input.ditherStrengthGuest : 0u;
    state.effectiveDitherAlpha = ditherAlpha;
    state.tevColors[3] = Rgba8{input.renderStateColor78.r, input.renderStateColor78.g,
                               input.renderStateColor78.b, ditherAlpha};
    if ((input.extraColorFlagWord & 0x8000u) != 0) {
      const uint8_t g2 = input.renderStateColor74.g;
      state.tevColors[2].r = g2;
      state.tevColors[2].g = g2;
      state.tevColors[2].b = g2;
      const uint8_t g3 = input.renderStateColor78.g;
      state.tevColors[3] = Rgba8{g3, g3, g3, ditherAlpha};
    }
  }

  apply_shared_reset(state, false);

  // 2A2A8(2, 0, 1): 2 channels, chan0 mask = A8 & ~AC, chan1 mask = AC
  state.numChans = 2;
  state.chanCtrl[0] = HothChanCtrlDesc{true, 0, 0, input.lightMaskA8 & ~input.lightMaskAC, 2, 1};
  state.chanCtrl[1] = HothChanCtrlDesc{true, 0, 0, input.lightMaskAC, 2, 1};
  // 7FD2F99C..F9DC: channels 2 & 3 alpha ctrl
  state.chanCtrl[2] = HothChanCtrlDesc{false, 0, 1, 0, 2, 1};
  state.chanCtrl[3] = HothChanCtrlDesc{false, 0, 1, 0, 2, 1};

  // Ambient & Material colors 4/5 (GX_COLOR0A0 / GX_COLOR1A1)
  state.chanAmb[0] = input.ambient4;
  state.chanAmb[1] = input.ambient5;
  state.chanMat[0] = input.material45;
  state.chanMat[1] = input.material45;

  // Depth 34F20(3, 1) and Blend 34E58(0)
  state.depthCompare = true;
  state.depthFunc = 3; // GX_LEQUAL
  state.depthUpdate = true;
  state.blendMode = 0; // GX_BM_NONE
  state.blendSrc = 0;
  state.blendDst = 0;
  state.blendOp = 5;

  // Optional groups in exact order: S+10B, S+12C, S+150
  if (input.opt10B != 0) {
    state.boundTexStage[4] = 0xFF04u; // sentinel for S+10C optional texture
    store_tex_matrix(state, 3u,
                     build_hoth_scale_matrix_2x4(input.scale10B, input.globalScaleAD74, input.globalZeroAD70));
    if (input.optionalSlot7LightActive) {
      state.lights[7] = NativeLightRecord{};
      state.lights[7].pos = input.slot7LightPos;
      state.slot7LightFlagCleared = true;
    }
  }
  if (input.opt12C != 0) {
    state.boundTexStage[5] = 0xFF05u; // sentinel for S+130 optional texture
    store_tex_matrix(state, 5u,
                     build_hoth_scale_matrix_2x4(input.scale12C, input.globalScaleAD74, input.globalZeroAD70));
  }
  if (input.opt150 != 0) {
    state.boundTexStage[6] = 0xFF06u; // sentinel for S+154 optional texture
    // Capture matrix from OLD offsets BEFORE advancing persistent offsets.
    store_tex_matrix(state, 7u,
                     build_hoth_anim_matrix_2x4(input.animScale8FE8, input.animScale8FEC,
                                                input.globalScaleAD74, input.globalZeroAD70,
                                                input.animOffsetOldX, input.animOffsetOldY));
    advance_hoth_anim_offsets(input.animOffsetOldX, input.animOffsetOldY, input.animDeltaMul,
                              input.animRate8FF0, input.animRate8FF4,
                              state.animOffsetNewX, state.animOffsetNewY);
    state.animOffsetsAdvanced = true;
  }

  // 3. Begin 7FCC5418..5494: invalidate caches & load base matrices 2*i + 9
  state.cacheTexF0 = {0xFF, 0xFF, 0xFF};
  state.cacheMode104 = {0xFF, 0xFF, 0xFF, 0xFF, 0xFF};
  state.cacheTexGenF4 = {0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu};
  state.alphaMode10A = 0;

  const size_t nBase = std::min<size_t>(input.baseMatrixCount, input.baseMatrices.size());
  for (size_t i = 0; i < nBase; ++i) {
    const uint32_t rawSel = uint32_t(i * 2u + 9u);
    store_tex_matrix(state, rawSel, input.baseMatrices[i]);
  }
}

bool lower_hoth_bucket(HothSemanticState& state, const HothPhaseInput& phase,
                       const HothBucketInput& bucket) noexcept {
  const uint32_t mode = bucket.bucketFlags & 3u;
  if (mode == 0 || mode > 3u) return false;

  const uint32_t sel0 = (bucket.bucketFlags >> 4) & 0xFu;
  const uint32_t sel1 = (bucket.bucketFlags >> 8) & 0xFu;
  const uint32_t sel2 = (bucket.bucketFlags >> 12) & 0xFu;

  // 7FCC5688 effective flag gating & signed-byte cache comparison
  const uint32_t effR6 = (phase.opt10B == 0) ? 0u : bucket.flagR6;
  const uint32_t effR7 = (phase.opt12C == 0) ? 0u : bucket.flagR7;
  const uint32_t effR8 = (phase.opt12C == 0) ? 0u : bucket.flagR8;
  const uint32_t opt150 = phase.opt150;

  const bool cacheHit =
      (int32_t(mode) == int32_t(int8_t(state.cacheMode104[0]))) &&
      (int32_t(effR6 & 0xFFu) == int32_t(int8_t(state.cacheMode104[1]))) &&
      (int32_t(opt150) == int32_t(int8_t(state.cacheMode104[4]))) &&
      (int32_t(effR7 & 0xFFu) == int32_t(int8_t(state.cacheMode104[2]))) &&
      (int32_t(effR8 & 0xFFu) == int32_t(int8_t(state.cacheMode104[3])));

  state.stage0LoadedOnMiss = false;
  if (!cacheHit) {
    MatRecord rec{};
    if (mode == 1) {
      // 7FD2FC18
      rec.stages = 0;
      rec.texgens = 1;
      apply_shared_reset(state, false);
      if ((effR7 & 0xFFu) != 0) apply_301A8(state, rec, effR8, 0);
      const uint32_t st = rec.stages;
      set_tev_order(state, st, 0, 1, 0xFF);
      const uint32_t bArg = ((effR7 & 0xFFu) != 0) ? 2u : 12u;
      set_tev_color_in(state, st, 15, bArg, 8, 15);
      set_tev_color_op(state, st, 0, 0, 0, 1, 3);
      if (st < 16) state.histColorOp[st] = 1;
      set_tev_alpha_in(state, st, 7, 7, 7, 0);
      rec.stages += 1;
      apply_303AC(state, phase, rec, opt150, effR6);
      apply_2A9E8(state, rec);
    } else if (mode == 2) {
      // 7FD2FD60
      rec.stages = 3;
      rec.texgens = 3;
      apply_shared_reset(state, false);
      set_tev_order(state, 0, 2, 0, 0xFF);
      set_tev_order(state, 1, 0, 1, 0xFF);
      set_tev_order(state, 2, 1, 2, 0xFF);
      set_tev_color_in(state, 0, 15, 15, 15, 8);
      set_tev_color_op(state, 0, 0, 0, 0, 1, 1);
      state.histColorOp[0] = 1;
      set_tev_color_in(state, 1, 15, 2, 8, 15);
      set_tev_color_in(state, 2, 8, 15, 3, 0);
      set_tev_color_op(state, 2, 0, 0, 0, 1, 3);
      state.histColorOp[2] = 1;
      set_tev_alpha_in(state, 0, 7, 7, 7, 4);
      set_tev_alpha_op(state, 0, 0, 0, 0, 1, 1);
      state.histAlphaOp[0] = 1;
      set_tev_alpha_in(state, 1, 6, 7, 1, 7);
      set_tev_alpha_in(state, 2, 7, 7, 7, 0);
      if ((effR7 & 0xFFu) != 0) apply_301A8(state, rec, effR8, 1);
      apply_303AC(state, phase, rec, opt150, effR6);
      apply_2A9E8(state, rec);
    } else {
      // mode == 3: 7FD2FF30
      rec.stages = 5;
      rec.texgens = 4;
      apply_shared_reset(state, false);
      set_tev_order(state, 0, 3, 0, 0xFF);
      set_tev_order(state, 1, 0, 1, 0xFF);
      set_tev_order(state, 2, 1, 2, 0xFF);
      set_tev_order(state, 3, 0xFF, 0xFF, 0xFF);
      set_tev_order(state, 4, 2, 3, 0xFF);
      set_tev_color_in(state, 0, 15, 15, 15, 8);
      set_tev_color_op(state, 0, 0, 0, 0, 1, 1);
      state.histColorOp[0] = 1;
      set_tev_color_in(state, 1, 15, 2, 8, 15);
      set_tev_color_in(state, 2, 15, 3, 8, 0);
      set_tev_color_in(state, 3, 2, 15, 15, 3);
      set_tev_color_op(state, 3, 0, 0, 0, 1, 2);
      state.histColorOp[3] = 1;
      set_tev_color_in(state, 4, 8, 15, 4, 0);
      set_tev_color_op(state, 4, 0, 0, 0, 1, 3);
      state.histColorOp[4] = 1;
      set_tev_alpha_in(state, 0, 7, 7, 7, 4);
      set_tev_alpha_op(state, 0, 0, 0, 0, 1, 1);
      state.histAlphaOp[0] = 1;
      set_tev_alpha_in(state, 1, 7, 7, 7, 0);
      set_tev_alpha_in(state, 2, 7, 7, 7, 0);
      set_tev_alpha_in(state, 3, 7, 7, 7, 0);
      set_tev_alpha_in(state, 4, 7, 7, 7, 0);
      if ((effR7 & 0xFFu) != 0) apply_301A8(state, rec, effR8, 1);
      apply_303AC(state, phase, rec, opt150, effR6);
      apply_2A9E8(state, rec);
    }

    state.cacheMode104[0] = static_cast<uint8_t>(mode);
    state.cacheMode104[1] = static_cast<uint8_t>(effR6 & 0xFFu);
    state.cacheMode104[2] = static_cast<uint8_t>(effR7 & 0xFFu);
    state.cacheMode104[3] = static_cast<uint8_t>(effR8 & 0xFFu);
    state.cacheMode104[4] = static_cast<uint8_t>(opt150 & 0xFFu);

    if (mode >= 2 && bucket.hasStage0Tile) {
      state.boundTexStage[0] = bucket.stage0TexIndex;
      state.stage0LoadedOnMiss = true;
    }
  }

  // Per-mode 5908/59B4, texgen 582C, cache invalidations, and texture binds 589C
  if (mode == 1) {
    apply_59B4(state);
    apply_589C(state, 0, phase.texIndexTableC8[sel0]);
    apply_582C(state, 0, sel0);
    state.cacheTexGenF4[1] = 0xFFFFFFFFu;
    state.cacheTexGenF4[2] = 0xFFFFFFFFu;
    state.cacheTexGenF4[3] = 0xFFFFFFFFu;
  } else if (mode == 2) {
    if (sel0 == phase.specialSelector84 || sel1 == phase.specialSelector84) {
      apply_5908(state, phase.specialSelector84, bucket.bucketFlags);
    } else {
      apply_59B4(state);
    }
    apply_582C(state, 0, sel0);
    apply_582C(state, 1, sel1);
    apply_582C(state, 2, bucket.extraTexGenSelector);
    state.cacheTexGenF4[3] = 0xFFFFFFFFu;
    apply_589C(state, 0, phase.texIndexTableC8[sel0]);
    apply_589C(state, 1, phase.texIndexTableC8[sel1]);
  } else {
    apply_59B4(state);
    apply_582C(state, 0, sel0);
    apply_582C(state, 1, sel1);
    apply_582C(state, 2, sel2);
    apply_582C(state, 3, bucket.extraTexGenSelector);
    apply_589C(state, 0, phase.texIndexTableC8[sel0]);
    apply_589C(state, 1, phase.texIndexTableC8[sel1]);
    apply_589C(state, 2, phase.texIndexTableC8[sel2]);
  }
  return true;
}

void lower_hoth_end(HothSemanticState& state, uint32_t savedCullMode) noexcept {
  state.texturePhase = 0;
  if (savedCullMode != 0xFFFFFFFFu) {
    // 800333A4 swaps modes 1 and 2
    uint32_t mapped = savedCullMode;
    if (mapped == 1u) mapped = 2u;
    else if (mapped == 2u) mapped = 1u;
    state.cullMode = static_cast<uint8_t>(mapped & 3u);
  }
}

bool remap_hoth_tex_matrices(const HothSemanticState& state, HothRemappedMatrices& out) noexcept {
  out = HothRemappedMatrices{};
  constexpr uint32_t kGxIdentity = 60u;
  constexpr uint32_t kGxTexMtx0 = 30u;
  constexpr uint8_t kGxTgBump0 = 2u;
  constexpr uint8_t kGxTgBump7 = 9u;

  auto mapSlot = [&](uint32_t rawMtx) -> uint32_t {
    if (rawMtx == kGxIdentity) return kGxIdentity;
    for (uint32_t s = 0; s < out.count; ++s) {
      if (out.rawSelectors[s] == rawMtx) return kGxTexMtx0 + s * 3u;
    }
    if (out.count >= 10u) return 0xFFFFFFFFu;
    const uint32_t slot = out.count++;
    out.rawSelectors[slot] = rawMtx;
    out.slots[slot] = Float2x4{{1.f, 0.f, 0.f, 0.f, 0.f, 1.f, 0.f, 0.f}};
    for (const auto& entry : state.loadedTexMatrices) {
      if (entry.rawSelector == rawMtx) {
        out.slots[slot] = entry.matrix;
        break;
      }
    }
    return kGxTexMtx0 + slot * 3u;
  };

  for (uint32_t i = 0; i < state.numTexGens && i < 8u; ++i) {
    const auto& src = state.texGens[i];
    if (src.type >= kGxTgBump0 && src.type <= kGxTgBump7) {
      out.texGenMappedMtx[i] = kGxIdentity;
    } else {
      const uint32_t mapped = mapSlot(src.rawMtx);
      if (mapped == 0xFFFFFFFFu) return false;
      out.texGenMappedMtx[i] = mapped;
    }
  }
  return true;
}

} // namespace rt::native_scene
