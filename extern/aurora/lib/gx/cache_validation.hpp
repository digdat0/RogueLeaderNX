// RL-NX: Cached pipeline records are optional hints. Reject unusable texgens without invoking a fatal shader build.
#pragma once
#include "pipeline.hpp"
#include "uber.hpp"

namespace aurora::gx {
// RL-NX: This runs only during cache loading; live draw state continues through the existing validation path.
inline bool cached_pipeline_config_valid(const PipelineConfig& config) noexcept {
  if (is_uber_config(config)) return true;
  const auto& sc = config.shaderConfig;
  if (sc.tevStageCount > sc.tevStages.size() || sc.numIndStages > sc.indStages.size()) return false;
  const auto coord_ok = [&](GXTexCoordID id) { return static_cast<u32>(id) < sc.tcgs.size(); };
  const auto map_ok = [](GXTexMapID id) { return static_cast<u32>(id) < MaxTextures; };
  u32 required = 0;
  for (u32 i = 0; i < sc.tevStageCount; ++i) {
    const auto& st = sc.tevStages[i];
    if (static_cast<u32>(st.colorOp.outReg) >= MaxTevRegs || static_cast<u32>(st.alphaOp.outReg) >= MaxTevRegs ||
        (st.channelId != GX_COLOR_NULL && static_cast<u32>(st.channelId) > GX_ALPHA_BUMPN)) return false;
    if (st.texMapId != GX_TEXMAP_NULL && !map_ok(st.texMapId)) return false;
    if (st.texCoordId != GX_TEXCOORD_NULL && !coord_ok(st.texCoordId)) return false;
    const auto tex_color = [](GXTevColorArg a) { return a == GX_CC_TEXC || a == GX_CC_TEXA; };
    const auto& c = st.colorPass;
    const auto& a = st.alphaPass;
    const bool texture = tex_color(c.a) || tex_color(c.b) || tex_color(c.c) || tex_color(c.d) ||
                         a.a == GX_CA_TEXA || a.b == GX_CA_TEXA || a.c == GX_CA_TEXA || a.d == GX_CA_TEXA;
    if (texture && st.texMapId != GX_TEXMAP_NULL) {
      if (!coord_ok(st.texCoordId)) return false;
      required |= 1u << st.texCoordId;
    }
    if (static_cast<u32>(st.indTexStage) >= sc.numIndStages) continue;
    const bool uses_coord = st.indTexMtxId != GX_ITM_OFF || st.indTexWrapS != GX_ITW_OFF ||
                            st.indTexWrapT != GX_ITW_OFF || st.indTexAddPrev;
    if (uses_coord && st.texCoordId != GX_TEXCOORD_NULL) required |= 1u << st.texCoordId;
    if (st.indTexMtxId != GX_ITM_OFF || st.channelId == GX_ALPHA_BUMP || st.channelId == GX_ALPHA_BUMPN) {
      const auto& ind = sc.indStages[st.indTexStage];
      if (!coord_ok(ind.texCoordId) || !map_ok(ind.texMapId)) return false;
      required |= 1u << ind.texCoordId;
    }
  }
  // RL-NX: Earlier generated coordinates can feed later texgens, including emboss bump.
  for (u32 pass = 0; pass < sc.tcgs.size(); ++pass) {
    for (u32 i = 0; i < sc.tcgs.size(); ++i) {
      if (!(required & (1u << i))) continue;
      const auto& tcg = sc.tcgs[i];
      if (tcg.type >= GX_TG_BUMP0 && tcg.type <= GX_TG_BUMP7) {
        if (tcg.embossSrc >= i) return false;
        required |= 1u << tcg.embossSrc;
        continue;
      }
      if (static_cast<u32>(tcg.type) > GX_TG_SRTG || static_cast<u32>(tcg.src) >= GX_MAX_TEXGENSRC) return false;
      if (tcg.src >= GX_TG_TEXCOORD0 && tcg.src <= GX_TG_TEXCOORD6) {
        const u32 source = tcg.src - GX_TG_TEXCOORD0;
        if (source >= i) return false;
        required |= 1u << source;
      }
      if (tcg.postMtx != GX_PTIDENTITY &&
          (static_cast<u32>(tcg.postMtx) < GX_PTTEXMTX0 ||
           static_cast<u32>(tcg.postMtx) >= GX_PTTEXMTX0 + 3u * MaxPTTexMtx ||
           (static_cast<u32>(tcg.postMtx) - GX_PTTEXMTX0) % 3u)) return false;
    }
  }
  return true;
}
} // namespace aurora::gx
