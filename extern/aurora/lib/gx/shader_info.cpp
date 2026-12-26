// RL-NX (Stage136): optional hardware experiments.
#ifdef __SWITCH__
#include "stage136.h"
#endif
#include "shader_info.hpp"

#include "../gfx/recording.hpp"
#include "uber.hpp"
#include "native_components.hpp" // RL-NX: Owned semantic comparison ingress.
#include "light_uniform_block.hpp" // RL-NX: Stage 64 byte-keyed FIFO uniform block.
#include "light_direction_cache.hpp" // RL-NX: cached CPU normalization, no shader source change.

#include <atomic>
#include <cmath>
#include <cstddef>

#include <tracy/Tracy.hpp>

// RL-NX (Stage131): Default uniformDirect, fifoLightBlock, and lightCache ON to eliminate
// ~2.5 KB/draw double-copy in build_uniform and 8x per-draw light normalization loops.
namespace {
std::atomic<bool> s_uniformDirect{true};
// RL-NX: Stage 64 control is shared; cache/counters belong to the FIFO owner.
std::atomic<bool> s_fifoLightBlock{true};
std::atomic<uint64_t> s_fifoLightCallsPublished{0},s_fifoLightReusedPublished{0};
uint64_t s_fifoLightCalls=0,s_fifoLightReused=0;
bool s_fifoLightReuseLogged=false;
// RL-NX: Stage 38 independent control and cumulative normalization decisions.
std::atomic<bool> s_lightCache{true};
std::atomic<uint64_t> s_lightHits{0}, s_lightMisses{0};
std::atomic<uint64_t> s_uniformCalls{0}, s_uniformBytes{0}, s_uniformFallbacks{0};
}
extern "C" void rlnxUniformDirectSet(int on) { s_uniformDirect.store(on != 0, std::memory_order_relaxed); }
// RL-NX: Stage 64 saved menu control and reporter snapshots, published every256 calls.
extern "C" void rlnxFifoLightBlockSet(int on){s_fifoLightBlock.store(on!=0,std::memory_order_relaxed);}
extern "C" int rlnxFifoLightBlockOn(){return s_fifoLightBlock.load(std::memory_order_relaxed);}
extern "C" void rlnxFifoLightBlockTotals(uint64_t* calls,uint64_t* reused){
  *calls=s_fifoLightCallsPublished.load(std::memory_order_relaxed);
  *reused=s_fifoLightReusedPublished.load(std::memory_order_relaxed);
}
extern "C" int rlnxUniformDirectOn() { return s_uniformDirect.load(std::memory_order_relaxed); }
extern "C" void rlnxUniformDirectTotals(uint64_t* calls, uint64_t* bytes, uint64_t* fallbacks) {
  *calls=s_uniformCalls.load(std::memory_order_relaxed);
  *bytes=s_uniformBytes.load(std::memory_order_relaxed);
  *fallbacks=s_uniformFallbacks.load(std::memory_order_relaxed);
}

// RL-NX: Safe publication from guest menu to the FIFO; cached entries themselves belong only to the FIFO.
extern "C" void rlnxLightCacheSet(int on) { s_lightCache.store(on!=0,std::memory_order_relaxed); }
extern "C" int rlnxLightCacheOn() { return s_lightCache.load(std::memory_order_relaxed); }
extern "C" void rlnxLightCacheTotals(uint64_t* hits,uint64_t* misses) {
  *hits=s_lightHits.load(std::memory_order_relaxed); *misses=s_lightMisses.load(std::memory_order_relaxed);
}
#ifdef __SWITCH__
extern "C" int rlnxNativeSceneOn(); // RL-NX (Stage148): native_scene_runtime.cpp, boot setting.
#endif
namespace aurora::gx {
namespace {
constexpr Module Log{"aurora::gx"};
// RL-NX (Stage148): matrix pool. 31 word offsets (postex 0-20, nrm 21-30), padded to 8 vec4u.
constexpr u32 kPoolIndexBytes = 128;
// Latched once, at the first shader info (boot pipeline seeding), from the STAGE 142 row. Writers
// follow ShaderInfo::mtxPool, never the live flag, so a later menu toggle cannot split the layout.
// Native scene workers cannot append storage: the pool stays off whenever NATIVE SCENE is wanted.
bool matrix_pool_latched() noexcept {
#ifdef __SWITCH__
  static const bool on = [] {
    const bool v = s136::on(s136::Stage138) && !rlnxNativeSceneOn();
    Log.info("MATRIX POOL {} (Stage148: STAGE 142 row at boot, off with NATIVE SCENE)", v ? "on" : "off");
    return v;
  }();
  return on;
#else
  return false;
#endif
}

bool is_alpha_bump_channel(GXChannelID id) { return id == GX_ALPHA_BUMP || id == GX_ALPHA_BUMPN; }

Light normalize_light_dir(Light light) {
  const double x = light.dir[0];
  const double y = light.dir[1];
  const double z = light.dir[2];
  const double len = std::sqrt(x * x + y * y + z * z);
  if (!std::isfinite(len)) {
    light.dir = {0.f, 0.f, 0.f};
  } else if (len > 0.0) {
    light.dir = {static_cast<float>(x / len), static_cast<float>(y / len), static_cast<float>(z / len)};
  }
  return light;
}

// RL-NX: Eight entries shared by specialized and uber serializers on the same FIFO thread.
detail::LightDirectionCache<Light, GX::MaxLights> s_lightDirections;
// RL-NX: Stage 64 contains only CPU bytes; valid across frame/storage changes.
detail::LightUniformBlock<Light,GX::MaxLights> s_lightUniformBlock;
void record_light_block(bool reused){
  ++s_fifoLightCalls;s_fifoLightReused+=reused;
  // RL-NX: Batched stores avoid shared atomic RMWs for every draw. Snapshots lag by at most255 calls.
  if(s_fifoLightCalls==1 || !(s_fifoLightCalls&255)){
    s_fifoLightCallsPublished.store(s_fifoLightCalls,std::memory_order_relaxed);
    s_fifoLightReusedPublished.store(s_fifoLightReused,std::memory_order_relaxed);
  }
  if(s_fifoLightCalls==1)Log.info("FIFO LIGHT BLOCK executed ({} bytes)",sizeof(g_gxState.lights));
  if(reused && !s_fifoLightReuseLogged){s_fifoLightReuseLogged=true;Log.info("FIFO LIGHT BLOCK reused identical input bytes");}
}
// RL-NX (Stage78): Read only the batch snapshot.
Vec4<float> texture_size_bias(const gfx::TextureBind& tex, const GXState& gx) {
  auto width = static_cast<float>(tex.texObj.width());
  auto height = static_cast<float>(tex.texObj.height());
  float vpBias = 0.f;
  if (const auto* r = tex.get_ref(); r && r->hasArbitraryMips) {
    const float viewportScale =
        std::min(gx.renderViewport.width / std::max(gx.logicalViewport.width, 1.f),
                 gx.renderViewport.height / std::max(gx.logicalViewport.height, 1.f));
    const float replacementScale = static_cast<float>(r->size.width) / std::max(width, 1.f);
    vpBias = std::log2(viewportScale / std::max(replacementScale, 0.001f));
  }
  return {width, height, tex.texObj.lod_bias() + vpBias, 0.0f};
}

void color_arg_reg_info(GXTevColorArg arg, const TevStage& stage, ShaderInfo& info) {
  switch (arg) {
  case GX_CC_CPREV:
  case GX_CC_APREV:
    if (!info.writesTevReg.test(GX_TEVPREV)) {
      info.loadsTevReg.set(GX_TEVPREV);
    }
    break;
  case GX_CC_C0:
  case GX_CC_A0:
    if (!info.writesTevReg.test(GX_TEVREG0)) {
      info.loadsTevReg.set(GX_TEVREG0);
    }
    break;
  case GX_CC_C1:
  case GX_CC_A1:
    if (!info.writesTevReg.test(GX_TEVREG1)) {
      info.loadsTevReg.set(GX_TEVREG1);
    }
    break;
  case GX_CC_C2:
  case GX_CC_A2:
    if (!info.writesTevReg.test(GX_TEVREG2)) {
      info.loadsTevReg.set(GX_TEVREG2);
    }
    break;
  case GX_CC_TEXC:
  case GX_CC_TEXA:
    if (stage.texMapId != GX_TEXMAP_NULL) {
      CHECK(stage.texCoordId != GX_TEXCOORD_NULL, "tex coord not bound");
      info.sampledTexCoords.set(stage.texCoordId);
      info.sampledTextures.set(stage.texMapId);
    }
    break;
  case GX_CC_RASC:
  case GX_CC_RASA:
    if (stage.channelId != GX_COLOR_NULL && stage.channelId != GX_COLOR_ZERO &&
        !is_alpha_bump_channel(stage.channelId)) {
      info.sampledColorChannels.set(color_channel(stage.channelId));
    }
    break;
  case GX_CC_KONST:
    switch (stage.kcSel) {
    case GX_TEV_KCSEL_K0:
    case GX_TEV_KCSEL_K0_R:
    case GX_TEV_KCSEL_K0_G:
    case GX_TEV_KCSEL_K0_B:
    case GX_TEV_KCSEL_K0_A:
      info.sampledKColors.set(0);
      break;
    case GX_TEV_KCSEL_K1:
    case GX_TEV_KCSEL_K1_R:
    case GX_TEV_KCSEL_K1_G:
    case GX_TEV_KCSEL_K1_B:
    case GX_TEV_KCSEL_K1_A:
      info.sampledKColors.set(1);
      break;
    case GX_TEV_KCSEL_K2:
    case GX_TEV_KCSEL_K2_R:
    case GX_TEV_KCSEL_K2_G:
    case GX_TEV_KCSEL_K2_B:
    case GX_TEV_KCSEL_K2_A:
      info.sampledKColors.set(2);
      break;
    case GX_TEV_KCSEL_K3:
    case GX_TEV_KCSEL_K3_R:
    case GX_TEV_KCSEL_K3_G:
    case GX_TEV_KCSEL_K3_B:
    case GX_TEV_KCSEL_K3_A:
      info.sampledKColors.set(3);
      break;
    default:
      break;
    }
    break;
  default:
    break;
  }
}

void alpha_arg_reg_info(GXTevAlphaArg arg, const TevStage& stage, ShaderInfo& info) {
  switch (arg) {
  case GX_CA_APREV:
    if (!info.writesTevReg.test(GX_TEVPREV)) {
      info.loadsTevReg.set(GX_TEVPREV);
    }
    break;
  case GX_CA_A0:
    if (!info.writesTevReg.test(GX_TEVREG0)) {
      info.loadsTevReg.set(GX_TEVREG0);
    }
    break;
  case GX_CA_A1:
    if (!info.writesTevReg.test(GX_TEVREG1)) {
      info.loadsTevReg.set(GX_TEVREG1);
    }
    break;
  case GX_CA_A2:
    if (!info.writesTevReg.test(GX_TEVREG2)) {
      info.loadsTevReg.set(GX_TEVREG2);
    }
    break;
  case GX_CA_TEXA:
    if (stage.texMapId != GX_TEXMAP_NULL) {
      CHECK(stage.texCoordId != GX_TEXCOORD_NULL, "tex coord not bound");
      info.sampledTexCoords.set(stage.texCoordId);
      info.sampledTextures.set(stage.texMapId);
    }
    break;
  case GX_CA_RASA:
    if (stage.channelId != GX_COLOR_NULL && stage.channelId != GX_COLOR_ZERO &&
        !is_alpha_bump_channel(stage.channelId)) {
      info.sampledColorChannels.set(color_channel(stage.channelId));
    }
    break;
  case GX_CA_KONST:
    switch (stage.kaSel) {
    case GX_TEV_KASEL_K0_R:
    case GX_TEV_KASEL_K0_G:
    case GX_TEV_KASEL_K0_B:
    case GX_TEV_KASEL_K0_A:
      info.sampledKColors.set(0);
      break;
    case GX_TEV_KASEL_K1_R:
    case GX_TEV_KASEL_K1_G:
    case GX_TEV_KASEL_K1_B:
    case GX_TEV_KASEL_K1_A:
      info.sampledKColors.set(1);
      break;
    case GX_TEV_KASEL_K2_R:
    case GX_TEV_KASEL_K2_G:
    case GX_TEV_KASEL_K2_B:
    case GX_TEV_KASEL_K2_A:
      info.sampledKColors.set(2);
      break;
    case GX_TEV_KASEL_K3_R:
    case GX_TEV_KASEL_K3_G:
    case GX_TEV_KASEL_K3_B:
    case GX_TEV_KASEL_K3_A:
      info.sampledKColors.set(3);
      break;
    default:
      break;
    }
    break;
  default:
    break;
  }
}

f32 tex_offset(GXTexOffset offs) noexcept {
  switch (offs) {
  default:
  case GX_TO_ZERO:
    return 0.f;
  case GX_TO_SIXTEENTH:
    return 1.f / 16.f;
  case GX_TO_EIGHTH:
    return 1.f / 8.f;
  case GX_TO_FOURTH:
    return 1.f / 4.f;
  case GX_TO_HALF:
    return 1.f / 2.f;
  case GX_TO_ONE:
    return 1.f;
  }
}

// RL-NX (Stage78): Read only the batch snapshot.
u32 point_texcoord_mask(const GXState& gx) noexcept {
  u32 mask = 0;
  for (int i = 0; i < MaxTexCoord; ++i) {
    if (gx.texCoordScales[i].pointOffset) {
      mask |= 1 << i;
    }
  }
  return mask;
}

// RL-NX (Stage78): Read only the batch snapshot.
u32 line_texcoord_mask(const GXState& gx) noexcept {
  u32 mask = 0;
  for (int i = 0; i < MaxTexCoord; ++i) {
    if (gx.texCoordScales[i].lineOffset) {
      mask |= 1 << i;
    }
  }
  return mask;
}
} // namespace

ShaderInfo build_shader_info(const ShaderConfig& config) noexcept {
  ZoneScoped;

  ShaderInfo info{
      // render/logical viewport size, proj, depth_range
      .uniformSize = 8 + 8 + 64 + 16,
  };
  if (config.zFreeze) {
    info.zFreeze = true;
    info.uniformSize += 16; // zfreeze_plane
  }

  if (config.lineMode != 0) {
    info.uniformSize += 4 + 4 + 4 + 4; // line_width, line_aspect_y, line_tex_offset, line_texcoord_mask
    info.lineMode = config.lineMode;
  }

  for (int attr = 0; attr < config.attrs.size(); attr++) {
    const auto attrType = config.attrs[attr].attrType;
    if ((attr == GX_VA_PNMTXIDX || (attr >= GX_VA_TEX0MTXIDX && attr <= GX_VA_TEX7MTXIDX)) && attrType == GX_DIRECT) {
      info.indexAttr.set(attr);
    } else if (attrType == GX_INDEX8 || attrType == GX_INDEX16) {
      info.indexAttr.set(attr);
    }
  }

  // 10 position matrices, 10 texture matrices, the GX_IDENTITY row, 10 normal matrices.
  info.uniformSize += sizeof(Mat3x4<float>) * 31;

  for (int i = 0; i < config.tevStageCount; ++i) {
    const auto& stage = config.tevStages[i];
    // Color pass
    color_arg_reg_info(stage.colorPass.a, stage, info);
    color_arg_reg_info(stage.colorPass.b, stage, info);
    color_arg_reg_info(stage.colorPass.c, stage, info);
    color_arg_reg_info(stage.colorPass.d, stage, info);
    info.writesTevReg.set(stage.colorOp.outReg);

    // Alpha pass
    alpha_arg_reg_info(stage.alphaPass.a, stage, info);
    alpha_arg_reg_info(stage.alphaPass.b, stage, info);
    alpha_arg_reg_info(stage.alphaPass.c, stage, info);
    alpha_arg_reg_info(stage.alphaPass.d, stage, info);
    if (!info.writesTevReg.test(stage.alphaOp.outReg)) {
      // If we're writing alpha to a register that's not been
      // written to in the shader, load from uniform buffer
      info.loadsTevReg.set(stage.alphaOp.outReg);
      info.writesTevReg.set(stage.alphaOp.outReg);
    }
  }
  for (int i = 0; i < config.tevStageCount; ++i) {
    const auto& stage = config.tevStages[i];
    // Skip if not enabled
    if (stage.indTexStage >= config.numIndStages) {
      continue;
    }
    const bool usesIndStage = stage.indTexMtxId != GX_ITM_OFF || is_alpha_bump_channel(stage.channelId);
    const bool usesTevTexCoord = stage.indTexMtxId != GX_ITM_OFF || stage.indTexWrapS != GX_ITW_OFF ||
                                 stage.indTexWrapT != GX_ITW_OFF || stage.indTexAddPrev;
    if (usesTevTexCoord && stage.texCoordId != GX_TEXCOORD_NULL) {
      info.sampledTexCoords.set(stage.texCoordId);
    }
    if (usesTevTexCoord && stage.texMapId != GX_TEXMAP_NULL &&
        (stage.indTexMtxId != GX_ITM_OFF || stage.indTexAddPrev)) {
      info.sampledTextures.set(stage.texMapId);
    }
    if (!usesIndStage) {
      continue;
    }
    info.usedIndStages.set(stage.indTexStage);
    const auto& indStage = config.indStages[stage.indTexStage];
    info.sampledTextures.set(indStage.texMapId);
    info.sampledTexCoords.set(indStage.texCoordId);
    info.sampledIndTextures.set(indStage.texMapId);
    // Track which indirect matrix is used
    if (stage.indTexMtxId >= GX_ITM_0 && stage.indTexMtxId <= GX_ITM_2) {
      info.usedIndTexMtxs.set(stage.indTexMtxId - GX_ITM_0);
    } else if (stage.indTexMtxId >= GX_ITM_S0 && stage.indTexMtxId <= GX_ITM_S2) {
      info.usedIndTexMtxs.set(stage.indTexMtxId - GX_ITM_S0);
    } else if (stage.indTexMtxId >= GX_ITM_T0 && stage.indTexMtxId <= GX_ITM_T2) {
      info.usedIndTexMtxs.set(stage.indTexMtxId - GX_ITM_T0);
    }
  }

  // Emboss bump needs its source texcoord generated and a light enabled
  for (int i = 0; i < info.sampledTexCoords.size(); ++i) {
    if (!info.sampledTexCoords.test(i)) {
      continue;
    }
    const auto& tcg = config.tcgs[i];
    if (tcg.type >= GX_TG_BUMP0 && tcg.type <= GX_TG_BUMP7) {
      info.sampledTexCoords.set(tcg.embossSrc);
      info.lightingEnabled = true;
    }
  }

  // Binormal / tangent wanted (emboss, or a texgen from them) by a vertex format without NBT
  // normals: the ones the vertex unit last held, from the uniform (GXState::nbtCache)
  {
    bool needsNbt = false;
    for (int i = 0; i < info.sampledTexCoords.size(); ++i) {
      const auto& tcg = config.tcgs[i];
      needsNbt = needsNbt || (info.sampledTexCoords.test(i) &&
                              ((tcg.type >= GX_TG_BUMP0 && tcg.type <= GX_TG_BUMP7) || tcg.src == GX_TG_BINRM ||
                               tcg.src == GX_TG_TANGENT));
    }
    const auto& nrm = config.attrs[GX_VA_NRM];
    if (needsNbt && (nrm.attrType == GX_NONE || nrm.cnt != 9)) {
      info.nbtCache = true;
      info.uniformSize += 2 * sizeof(Vec4<float>); // nbt_cache
    }
  }

  // Texgens can consume a color channel even when TEV never reads it directly.
  // Include these channels before calculating lighting and uniform requirements.
  for (int i = 0; i < info.sampledTexCoords.size(); ++i) {
    if (!info.sampledTexCoords.test(i)) {
      continue;
    }
    const auto& tcg = config.tcgs[i];
    if (tcg.type >= GX_TG_BUMP0 && tcg.type <= GX_TG_BUMP7) {
      continue;
    }
    if (tcg.src == GX_TG_COLOR0) {
      info.sampledColorChannels.set(0);
    } else if (tcg.src == GX_TG_COLOR1) {
      info.sampledColorChannels.set(1);
    }
  }

  info.uniformSize += info.loadsTevReg.count() * sizeof(Vec4<float>);
  for (int i = 0; i < info.sampledColorChannels.size(); ++i) {
    if (info.sampledColorChannels.test(i)) {
      const auto& cc = config.colorChannels[i];
      const auto& cca = config.colorChannels[i + GX_ALPHA0];
      if (cc.lightingEnabled || cca.lightingEnabled) {
        info.lightingEnabled = true;
      }
    }
  }
  if (info.lightingEnabled) {
    // Lights + light state for all channels
    info.uniformSize += 16 + sizeof(Light) * GX::MaxLights;
  }
  for (int i = 0; i < info.sampledColorChannels.size(); ++i) {
    if (info.sampledColorChannels.test(i)) {
      const auto& cc = config.colorChannels[i];
      if (cc.lightingEnabled && cc.ambSrc == GX_SRC_REG) {
        info.uniformSize += sizeof(Vec4<float>);
      }
      if (cc.matSrc == GX_SRC_REG) {
        info.uniformSize += sizeof(Vec4<float>);
      }
      const auto& cca = config.colorChannels[i + GX_ALPHA0];
      if (cca.lightingEnabled && cca.ambSrc == GX_SRC_REG) {
        info.uniformSize += sizeof(Vec4<float>);
      }
      if (cca.matSrc == GX_SRC_REG) {
        info.uniformSize += sizeof(Vec4<float>);
      }
    }
  }
  info.uniformSize += info.sampledKColors.count() * sizeof(Vec4<float>);
  for (int i = 0; i < info.sampledTexCoords.size(); ++i) {
    if (!info.sampledTexCoords.test(i)) {
      continue;
    }
    const auto& tcg = config.tcgs[i];
    if (tcg.postMtx != GX_PTIDENTITY) {
      u32 postMtxIdx = (tcg.postMtx - GX_PTTEXMTX0) / 3;
      info.usesPTTexMtx.set(postMtxIdx);
    }
  }
  if (info.usesPTTexMtx.any()) {
    info.uniformSize += sizeof(Mat3x4<float>) * MaxPTTexMtx;
  }
  if (config.fogType != GX_FOG_NONE) {
    info.usesFog = true;
    info.uniformSize += sizeof(Fog);
  }
  info.uniformSize += MaxTexCoord * sizeof(Vec4<float>);
  if (info.usedIndTexMtxs.any()) {
    info.uniformSize += MaxIndTexMtxs * sizeof(Mat2x4<float>);
  }
  info.uniformSize += info.sampledTextures.count() * sizeof(Vec4<float>);
  // RL-NX (Stage148/156b): the split-uniform family (same test as shader.cpp material137, including usesPTTexMtx)
  // reads its 31 matrices from the frame's storage pool. The uniform keeps 31 word offsets (128 bytes) instead.
  if (!config.sceneConstants && !info.usedIndTexMtxs.any() && !info.zFreeze &&
      !info.nbtCache && info.lineMode == 0 && matrix_pool_latched()) {
    info.mtxPool = true;
    info.uniformSize -= sizeof(Mat3x4<float>) * 31;
    info.uniformSize += kPoolIndexBytes;
  }
  info.uniformSize = gfx::align_uniform(info.uniformSize);
  if (info.uniformSize > MaxUniformSize) {
    Log.fatal("Uniform size exceeds maximum: {} > {}", info.uniformSize, MaxUniformSize);
  }
  // RL-NX (Stage164): Precompute uniformLayoutBits once per ShaderInfo (avoids 7 bitset conversions per draw).
  info.uniformLayoutBits = (u64(info.uniformSize) << 32) | info.loadsTevReg.to_ulong() |
                           (info.sampledColorChannels.to_ulong() << 4) | (info.sampledKColors.to_ulong() << 8) |
                           (info.sampledTextures.to_ulong() << 12) | (u64(info.lightingEnabled) << 20) |
                           (u64(info.usesFog) << 21) | (u64(info.mtxPool) << 22) |
                           (u64(info.usesPTTexMtx.any()) << 23);
  return info;
}

static bool stage_samples_texture(const TevStage& stage) noexcept {
  if (stage.texMapId == GX_TEXMAP_NULL) {
    return false;
  }
  const auto isTexColor = [](GXTevColorArg arg) { return arg == GX_CC_TEXC || arg == GX_CC_TEXA; };
  const auto& c = stage.colorPass;
  const auto& a = stage.alphaPass;
  return isTexColor(c.a) || isTexColor(c.b) || isTexColor(c.c) || isTexColor(c.d) || a.a == GX_CA_TEXA ||
         a.b == GX_CA_TEXA || a.c == GX_CA_TEXA || a.d == GX_CA_TEXA;
}

static std::string describe_texturing(const ShaderConfig& config, u32 numTexGens) {
  std::string out = fmt::format("numTexGens {} numTevStages {} numIndStages {}", numTexGens, config.tevStageCount,
                                config.numIndStages);
  for (u32 i = 0; i < config.tevStageCount; ++i) {
    const auto& st = config.tevStages[i];
    out += fmt::format("\n  tev{}: texCoord {} texMap {} channel {} color {} {} {} {} alpha {} {} {} {} | indStage {} "
                       "indMtx {} wrap {} {} addPrev {}",
                       i, underlying(st.texCoordId), underlying(st.texMapId), underlying(st.channelId),
                       underlying(st.colorPass.a), underlying(st.colorPass.b), underlying(st.colorPass.c),
                       underlying(st.colorPass.d), underlying(st.alphaPass.a), underlying(st.alphaPass.b),
                       underlying(st.alphaPass.c), underlying(st.alphaPass.d), underlying(st.indTexStage),
                       underlying(st.indTexMtxId), underlying(st.indTexWrapS), underlying(st.indTexWrapT),
                       st.indTexAddPrev);
  }
  for (u32 i = 0; i < config.numIndStages; ++i) {
    const auto& ind = config.indStages[i];
    out += fmt::format("\n  ind{}: texCoord {} texMap {}", i, underlying(ind.texCoordId), underlying(ind.texMapId));
  }
  return out;
}

void validate_shader_config(const ShaderConfig& config, const ShaderInfo& info, u32 numTexGens) noexcept {
  for (u32 i = 0; i < info.sampledTexCoords.size(); ++i) {
    if (!info.sampledTexCoords.test(i)) {
      continue;
    }
    const auto& tcg = config.tcgs[i];
    if (tcg.src == GX_MAX_TEXGENSRC && !(tcg.type >= GX_TG_BUMP0 && tcg.type <= GX_TG_BUMP7)) {
      UNLIKELY FATAL("GX: a stage reads texcoord {}, but no texgen makes it (undefined on console). Usually a "
                     "TEV or indirect stage is still set from an earlier draw.\n{}",
                     i, describe_texturing(config, numTexGens));
    }
    if (tcg.src >= GX_TG_TEX0 && tcg.src <= GX_TG_TEX7) {
      const auto attr = static_cast<GXAttr>(GX_VA_TEX0 + (tcg.src - GX_TG_TEX0));
      if (config.attrs[attr].attrType == GX_NONE) {
        UNLIKELY FATAL("GX: texgen {} reads vertex attribute TEX{}, but the vertex descriptor does not have it "
                       "(undefined on console). Usually the texgen or the TEV stage is still set from an "
                       "earlier draw.\n{}",
                       i, static_cast<int>(tcg.src - GX_TG_TEX0), describe_texturing(config, numTexGens));
      }
    }
  }
  for (u32 i = 0; i < config.tevStageCount; ++i) {
    const auto& stage = config.tevStages[i];
    if (stage.indTexMtxId != GX_ITM_OFF && stage.indTexStage >= config.numIndStages &&
        stage_samples_texture(stage)) {
      static std::atomic<u32> sReported{0};
      if (sReported.fetch_add(1, std::memory_order_relaxed) < 8) {
        Log.warn("GX: TEV stage {} uses indirect stage {}, but only {} indirect stages are enabled (undefined on "
                 "console, drawn without the indirect offset). Usually the TEV stage is still set from an earlier "
                 "draw.\n{}",
                 i, underlying(stage.indTexStage), config.numIndStages, describe_texturing(config, numTexGens));
      }
    }
  }
}

// RL-NX (Stage78): Read only the batch snapshot.
static Mat4x4<float> draw_projection(const GXState& gx) noexcept {
  auto proj = gx.proj;
  if constexpr (UseReversedZ) {
    proj.m2 = proj.m2 * Vec4{-1.f, -1.f, -1.f, -1.f};
  } else {
    proj.m2 = proj.m2 + proj.m3;
  }
  apply_widescreen_scale(proj, gx);
  return proj;
}

// RL-NX (Stage152): Owner-thread cached draw_projection keyed on projGen + widescreen scale/add fields.
static const Mat4x4<float>& draw_projection_owner(const GXState& gx) noexcept {
  static Mat4x4<float> s_proj{};
  static u64 s_gen = UINT64_MAX;
  static float s_xs = 0.f, s_xos = 0.f, s_xa = 0.f, s_ys = 0.f, s_ya = 0.f;
  if (s_gen != gx.projGen || s_xs != gx.projXScale || s_xos != gx.projXOffsetScale ||
      s_xa != gx.projXAdd || s_ys != gx.projYScale || s_ya != gx.projYAdd) [[unlikely]] {
    s_proj = draw_projection(gx);
    s_gen = gx.projGen;
    s_xs = gx.projXScale;
    s_xos = gx.projXOffsetScale;
    s_xa = gx.projXAdd;
    s_ys = gx.projYScale;
    s_ya = gx.projYAdd;
  }
  return s_proj;
}

// The viewport's depth range is applied in the vertex shader (the render pass viewport always
// spans 0-1): games may use ranges WebGPU cannot express, e.g. far = 10, where hardware
// saturates the 24-bit depth.
// RL-NX (Stage78): Read only the batch snapshot.
static Vec4<f32> draw_depth_range(const GXState& gx) noexcept {
  const auto& vp = gx.logicalViewport;
  const f32 range = vp.zfar - vp.znear;
  return Vec4<f32>{UseReversedZ ? 1.f - vp.zfar : vp.znear, range, 0.f, 0.f};
}

// RL-NX (Stage78): Read only the batch snapshot.
static Fog draw_fog(const GXState& gx) noexcept {
  const auto& state = gx.fog;
  const float logicalWidth = std::max(gx.logicalViewport.width, 1.f);
  const float renderWidth = std::max(gx.renderViewport.width, 1.f);
  Fog fog{
      .color = state.color,
      .a = state.a,
      .b = state.b,
      .c = state.c,
      .rangeCenter = ((static_cast<float>(state.rangeCenter) - gx.logicalViewport.left) / logicalWidth) * 2.f -
                     1.f + (gx.renderViewport.left / renderWidth) * 2.f,
  };
  for (u32 i = 0; i < state.rangeK.size(); ++i) {
    const u32 source = (i & ~1u) | (1u - (i & 1u));
    fog.rangeK[i / 4][i % 4] = static_cast<float>(state.rangeK[source]) / 64.f;
  }
  fog.rangeK[2][2] = fog.rangeK[2][1];
  fog.rangeK[2][3] = fog.rangeK[2][1];
  return fog;
}

// RL-NX (136C): the owner still consumes dirty masks in exactly one place.
struct UnifiedMtxBlock {
  std::array<Mat3x4<float>, MaxPnMtx> pos{};
  std::array<Mat3x4<float>, MaxTexMtx> tex{};
  Mat3x4<float> id{{1.f, 0.f, 0.f, 0.f}, {0.f, 1.f, 0.f, 0.f}, {0.f, 0.f, 1.f, 0.f}};
  std::array<Mat3x4<float>, MaxPnMtx> nrm{};
};
static_assert(sizeof(UnifiedMtxBlock)==1488);
// Keep the cached matrices in their final position inside the CPU template.
// Even a fallback owner update invalidates any previous range via the revision.
struct alignas(16) OwnerBlock {
  uint8_t header[96];
  UnifiedMtxBlock matrices;
  uint8_t material[MaxUniformSize - 96 - sizeof(UnifiedMtxBlock)];
};
static_assert(offsetof(OwnerBlock, matrices)==96 && offsetof(OwnerBlock, material)==1584);
static OwnerBlock ownerBlock{};
static u64 matrixRevision = 0;
// RL-NX (Stage148): matrix pool state, FIFO owner only. Bit i of s_poolStale means matrix i of the
// owner block (UnifiedMtxBlock order: pos 0-9, tex 10-19, identity 20, nrm 21-30) has no copy in the
// current frame's storage yet. A new frame packet makes every slot stale.
static u32 s_poolFrame = UINT32_MAX;
static u32 s_poolStale = 0x7FFFFFFFu;
static std::array<u32, 32> s_poolWord{};
static std::atomic<uint64_t> s_poolAppends{0}, s_poolAppendBytes{0}, s_poolTables{0};
static u64 s_posBlockGen = 0, s_texBlockGen = 0, s_nrmBlockGen = 0; // RL-NX (Stage156): hoisted for pool_capture_header_224/pool_push_single_tex_mtx.
static const UnifiedMtxBlock& owner_matrices(const GXState& gx, bool compare=false) noexcept {
    auto& s_mtxBlock = ownerBlock.matrices;
    bool changed = false;
    auto update = [&](auto& dst, const auto& value) {
      // RL-NX: Stage 146. A proven equal matrix needs neither a store nor a revision.
      if (!changed && compare && std::memcmp(&dst,&value,sizeof(dst))==0) return;
      changed=true;
      dst=value;
      // RL-NX (Stage148): every store also needs a new pool copy (a revision bump goes with it).
      s_poolStale |= 1u << ((reinterpret_cast<const u8*>(&dst) - reinterpret_cast<const u8*>(&s_mtxBlock)) /
                            sizeof(Mat3x4<float>));
    };
    if (s_posBlockGen != gx.posMtxGen) {
      u16 dirty = (s_posBlockGen == 0) ? 0x3FFu : g_gxState.posMtxDirtyMask;
      while (dirty) {
        const u32 idx = static_cast<u32>(__builtin_ctz(dirty));
        dirty &= static_cast<u16>(dirty - 1u);
        update(s_mtxBlock.pos[idx], gx.pnMtx[idx].pos);
      }
      g_gxState.posMtxDirtyMask = 0;
      s_posBlockGen = gx.posMtxGen;
    }
    if (s_texBlockGen != gx.texMtxGen) {
      u16 dirty = (s_texBlockGen == 0) ? 0x3FFu : g_gxState.texMtxDirtyMask;
      while (dirty) {
        const u32 idx = static_cast<u32>(__builtin_ctz(dirty));
        dirty &= static_cast<u16>(dirty - 1u);
        update(s_mtxBlock.tex[idx], gx.texMtxs[idx]);
      }
      g_gxState.texMtxDirtyMask = 0;
      s_texBlockGen = gx.texMtxGen;
    }
    if (s_nrmBlockGen != gx.nrmMtxGen) {
      u16 dirty = (s_nrmBlockGen == 0) ? 0x3FFu : g_gxState.nrmMtxDirtyMask;
      while (dirty) {
        const u32 idx = static_cast<u32>(__builtin_ctz(dirty));
        dirty &= static_cast<u16>(dirty - 1u);
        update(s_mtxBlock.nrm[idx], gx.pnMtx[idx].nrm);
      }
      g_gxState.nrmMtxDirtyMask = 0;
      s_nrmBlockGen = gx.nrmMtxGen;
    }
    if (changed) ++matrixRevision;
    return s_mtxBlock;
}
// RL-NX (Stage148/152): write the 31 pool word offsets for the owner block as it stands (call after
// owner_matrices). Single-writer relaxed stores replace per-draw LL/SC fetch_add atomics, and
// unchanged poolBlock.index skips redundant 128B memcpy.
static bool s_poolBlockSynced = false;
static uint64_t s_poolAppendsLocal = 0, s_poolAppendBytesLocal = 0, s_poolTablesLocal = 0;
static void pool_index(u32* out, u32 frame, bool isPoolBlock = false) noexcept {
    if (s_poolFrame != frame) [[unlikely]] {
      s_poolFrame = frame;
      s_poolStale = 0x7FFFFFFFu;
      s_poolBlockSynced = false;
    }
    u32 stale = s_poolStale;
    if (stale) {
      const auto* block = reinterpret_cast<const u8*>(&ownerBlock.matrices);
      while (stale) {
        const u32 first = static_cast<u32>(__builtin_ctz(stale));
        u32 end = first;
        while (end < 31u && ((stale >> end) & 1u)) ++end;
        const u32 bytes = (end - first) * u32(sizeof(Mat3x4<float>));
        const gfx::Range r = gfx::push_storage_packed(block + size_t(first) * sizeof(Mat3x4<float>), bytes);
        for (u32 i = first; i < end; ++i) {
          s_poolWord[i] = (r.offset + (i - first) * u32(sizeof(Mat3x4<float>))) / 4u;
          stale &= ~(1u << i);
        }
        ++s_poolAppendsLocal;
        s_poolAppendBytesLocal += bytes;
      }
      if ((s_poolAppendsLocal & 255u) == 0u) { // RL-NX (Stage162): batch counter atomics every 256 appends
        s_poolAppends.store(s_poolAppendsLocal, std::memory_order_relaxed);
        s_poolAppendBytes.store(s_poolAppendBytesLocal, std::memory_order_relaxed);
      }
      s_poolStale = 0;
      s_poolBlockSynced = false;
    }
    if (out != nullptr && (!isPoolBlock || !s_poolBlockSynced)) {
      std::memcpy(out, s_poolWord.data(), kPoolIndexBytes);
      if (isPoolBlock) s_poolBlockSynced = true;
    }
    if ((++s_poolTablesLocal & 255u) == 0u) { // RL-NX (Stage162): batch table counter atomic every 256 calls
      s_poolTables.store(s_poolTablesLocal, std::memory_order_relaxed);
    }
}
// RL-NX (Stage148): pool shaders keep the header, then the offset table, then the material, at the
// same field offsets as the shader's Uniform struct.
struct alignas(16) PoolOwnerBlock {
  uint8_t header[96];
  u32 index[32];
  uint8_t material[MaxUniformSize - 96 - kPoolIndexBytes];
};
static_assert(offsetof(PoolOwnerBlock, index)==96 && offsetof(PoolOwnerBlock, material)==224);
static PoolOwnerBlock poolBlock{};
// RL-NX (Stage148): cumulative pool appends, appended bytes and offset tables written ([pm-148]).
void matrix_pool_totals(uint64_t* out) noexcept {
  out[0]=s_poolAppends.load(std::memory_order_relaxed);
  out[1]=s_poolAppendBytes.load(std::memory_order_relaxed);
  out[2]=s_poolTables.load(std::memory_order_relaxed);
  out[3]=matrix_pool_latched() ? 1 : 0;
}

// RL-NX (Stage156/156c): Capture the live 224-byte Uniform header + pool index for an active mtxPool draw
// before appending a posMtx- or texMtx-differing tile to it.
bool pool_capture_header_224(u8 out224[224], u32 slot, u32& outSlotWord) noexcept {
  const u32 curFrame = gfx::current_frame();
  // RL-NX (Stage156d): Require ALL 31 pool slots to be live in curFrame (s_poolStale == 0) so no
  // stale previous-frame abuf offset can ever be copied into header224.
  if (s_poolFrame != curFrame || slot >= 20u || s_poolStale != 0u) return false;
  if (slot < MaxPnMtx) {
    if (s_texBlockGen != g_gxState.texMtxGen || s_nrmBlockGen != g_gxState.nrmMtxGen) return false;
  } else {
    if (s_posBlockGen != g_gxState.posMtxGen || s_nrmBlockGen != g_gxState.nrmMtxGen) return false;
  }
  const auto& gx = g_gxState;
  const float vp4[4] = {gx.renderViewport.width, gx.renderViewport.height,
                        gx.logicalViewport.width, gx.logicalViewport.height};
  std::memcpy(out224, vp4, 16);
  const auto& proj = draw_projection_owner(gx);
  std::memcpy(out224 + 16, &proj, 64);
  const auto dr = draw_depth_range(gx);
  std::memcpy(out224 + 80, &dr, 16);
  std::memcpy(out224 + 96, s_poolWord.data(), kPoolIndexBytes);
  outSlotWord = s_poolWord[slot];
  return true;
}

// RL-NX (Stage156/156c): Append a single updated posMtx (slot 0..9) or texMtx (slot 10..19) to the matrix pool
// and sync owner caches so append_grid() can batch consecutive same-texture tiles without build_uniform().
u32 pool_push_single_mtx(u32 slot) noexcept {
  auto& gx = g_gxState;
  const bool isPos = slot < MaxPnMtx;
  const u32 idx = isPos ? slot : (slot - MaxPnMtx);
  const auto& mtx = isPos ? gx.pnMtx[idx].pos : gx.texMtxs[idx];
  auto& dst = isPos ? ownerBlock.matrices.pos[idx] : ownerBlock.matrices.tex[idx];
  if (std::memcmp(&dst, &mtx, sizeof(Mat3x4<float>)) != 0) {
    dst = mtx;
    ++matrixRevision;
    const gfx::Range r = gfx::push_storage_packed(reinterpret_cast<const u8*>(&mtx), sizeof(Mat3x4<float>));
    s_poolWord[slot] = r.offset / 4u;
    ++s_poolAppendsLocal;
    s_poolAppendBytesLocal += sizeof(Mat3x4<float>);
    s_poolAppends.store(s_poolAppendsLocal, std::memory_order_relaxed);
    s_poolAppendBytes.store(s_poolAppendBytesLocal, std::memory_order_relaxed);
    s_poolBlockSynced = false;
  }
  s_poolStale &= ~(1u << slot);
  if (isPos) {
    gx.posMtxDirtyMask = 0;
    s_posBlockGen = gx.posMtxGen;
  } else {
    gx.texMtxDirtyMask = 0;
    s_texBlockGen = gx.texMtxGen;
  }
  return s_poolWord[slot];
}

// RL-NX (Stage186): the 31 pool word offsets of the last built uniform; null when they are not all in this frame's storage.
const u32* pool_words_last() noexcept {
  return s_poolFrame == gfx::current_frame() && s_poolStale == 0u ? s_poolWord.data() : nullptr;
}
// RL-NX (Stage186): the same for the matrices as they are now: copies the changed ones to the pool. Preparation owner only.
const u32* pool_words_now() noexcept {
  (void)owner_matrices(g_gxState);
  pool_index(nullptr, gfx::current_frame());
  return s_poolWord.data();
}

template<bool OwnerCaches, typename Writer>
static void fill_material(Writer& buf, const ShaderInfo& info, const GXState& gx,
                          const std::array<Vec4<f32>, MaxTextures>* textureValues) noexcept {
  // RL-NX (Stage117): Iterate only set bits of loadsTevReg.
  for (unsigned m = static_cast<unsigned>(info.loadsTevReg.to_ulong()); m != 0; m &= m - 1u) {
    buf.append(gx.colorRegs[__builtin_ctz(m)]);
  }
  if (info.lightingEnabled) {
    // RL-NX: Pure workers do not touch normalization caches, logging, controls, or counters.
    if constexpr (!OwnerCaches) {
      for (const auto& light : gx.lights) buf.append(normalize_light_dir(light));
    } else {
    // Lights
    static_assert(sizeof(gx.lights) == 80 * GX::MaxLights);
    // RL-NX: Keep the live Light's color/position/attenuation; reuse only bit-identical direction normalization.
    const bool cache=s_lightCache.load(std::memory_order_relaxed);
    uint64_t hits=0;
    // RL-NX: Stage 64 reuse only the normalized light bytes. Channel masks and
    // every other uniform field below are still sampled/serialized live.
    if(s_fifoLightBlock.load(std::memory_order_relaxed)){
      bool reused=false;
      const auto& block=s_lightUniformBlock.get(gx.lights,cache,
        [&](const Light& light,std::size_t slot){
          bool hit=false;auto packed=s_lightDirections.get(light,slot,cache,normalize_light_dir,hit);hits+=hit;return packed;
        },reused,gx.lightsGen); // RL-NX (Stage118): O(1) lightsGen fast-path.
      if(reused)hits=GX::MaxLights;
      buf.append(block.data(),sizeof(block));
      record_light_block(reused);
    }else{
    for (u32 i=0;i<GX::MaxLights;++i) {
      bool hit=false;
      buf.append(s_lightDirections.get(gx.lights[i],i,cache,normalize_light_dir,hit));
      hits+=hit;
    }
    }
    // RL-NX (Stage117): Batch light hit/miss counters every 256 draws to eliminate 2 atomic RMWs per draw on Core 0.
    if (cache) {
      static uint64_t s_batchedHits = 0, s_batchedMisses = 0, s_batchedCount = 0;
      s_batchedHits += hits;
      s_batchedMisses += GX::MaxLights - hits;
      if ((++s_batchedCount & 255u) == 0) {
        s_lightHits.fetch_add(s_batchedHits, std::memory_order_relaxed);
        s_lightMisses.fetch_add(s_batchedMisses, std::memory_order_relaxed);
        s_batchedHits = 0;
        s_batchedMisses = 0;
      }
    }
    }
    // Light state for all channels
    const u32 lightMasks[4] = {
        static_cast<u32>(gx.colorChannelState[0].lightMask.to_ulong()),
        static_cast<u32>(gx.colorChannelState[1].lightMask.to_ulong()),
        static_cast<u32>(gx.colorChannelState[2].lightMask.to_ulong()),
        static_cast<u32>(gx.colorChannelState[3].lightMask.to_ulong()),
    };
    buf.append(lightMasks, sizeof(lightMasks));
  }
  for (unsigned m = static_cast<unsigned>(info.sampledColorChannels.to_ulong()); m != 0; m &= m - 1u) {
    const int i = __builtin_ctz(m);
    const auto& ccc = gx.colorChannelConfig[i];
    const auto& ccs = gx.colorChannelState[i];
    if (ccc.lightingEnabled && ccc.ambSrc == GX_SRC_REG) {
      buf.append(ccs.ambColor);
    }
    if (ccc.matSrc == GX_SRC_REG) {
      buf.append(ccs.matColor);
    }
    const auto& ccca = gx.colorChannelConfig[i + GX_ALPHA0];
    const auto& ccsa = gx.colorChannelState[i + GX_ALPHA0];
    if (ccca.lightingEnabled && ccca.ambSrc == GX_SRC_REG) {
      buf.append(ccsa.ambColor);
    }
    if (ccca.matSrc == GX_SRC_REG) {
      buf.append(ccsa.matColor);
    }
  }
  for (unsigned m = static_cast<unsigned>(info.sampledKColors.to_ulong()); m != 0; m &= m - 1u) {
    buf.append(gx.kcolors[__builtin_ctz(m)]);
  }
  if (info.usesPTTexMtx.any()) {
    // RL-NX (Stage103): single 960B bulk copy instead of 20 append calls.
    buf.append(gx.ptTexMtxs.data(), sizeof(gx.ptTexMtxs));
  }
  if (info.usesFog) {
    // RL-NX (Stage122): Cache computed Fog uniform block keyed on fogGen + viewport to skip 10-iter loop per foggy draw.
    if constexpr (OwnerCaches) {
      static Fog s_fogBlock{};
      static u64 s_fogGen = 0;
      static float s_fogLvpLeft = 0.f, s_fogLvpWidth = 0.f, s_fogRvpLeft = 0.f, s_fogRvpWidth = 0.f;
      if (s_fogGen != gx.fogGen || s_fogLvpLeft != gx.logicalViewport.left ||
          s_fogLvpWidth != gx.logicalViewport.width || s_fogRvpLeft != gx.renderViewport.left ||
          s_fogRvpWidth != gx.renderViewport.width) {
        s_fogBlock = draw_fog(gx);
        s_fogGen = gx.fogGen;
        s_fogLvpLeft = gx.logicalViewport.left;
        s_fogLvpWidth = gx.logicalViewport.width;
        s_fogRvpLeft = gx.renderViewport.left;
        s_fogRvpWidth = gx.renderViewport.width;
      }
      buf.append(&s_fogBlock, sizeof(s_fogBlock));
    } else {
      buf.append(draw_fog(gx));
    }
  }
  // RL-NX (Stage106/121): Cached float4 texCoordScales block skips 16 u16->f32 conversions per draw when unchanged.
  if constexpr (OwnerCaches) {
    static std::array<Vec4<f32>, MaxTexCoord> s_scaleBlock{};
    static u64 s_scaleBlockGen = 0;
    if (s_scaleBlockGen != gx.texScaleGen) {
      for (size_t i = 0; i < gx.texCoordScales.size(); ++i) {
        s_scaleBlock[i] = Vec4<f32>{static_cast<f32>(gx.texCoordScales[i].scaleS) + 1.0f,
                                    static_cast<f32>(gx.texCoordScales[i].scaleT) + 1.0f, 0.0f, 0.0f};
      }
      s_scaleBlockGen = gx.texScaleGen;
    }
    buf.append(s_scaleBlock.data(), sizeof(s_scaleBlock));
  } else if constexpr (std::is_same_v<Writer, gfx::UniformWriter>) {
    auto* dst = buf.alloc(sizeof(Vec4<f32>) * MaxTexCoord);
    for (size_t i = 0; i < gx.texCoordScales.size(); ++i) {
      const Vec4<f32> v{static_cast<f32>(gx.texCoordScales[i].scaleS) + 1.0f,
                        static_cast<f32>(gx.texCoordScales[i].scaleT) + 1.0f, 0.0f, 0.0f};
      std::memcpy(dst + i * sizeof(Vec4<f32>), &v, sizeof(Vec4<f32>));
    }
  } else {
    std::array<Vec4<f32>, MaxTexCoord> scaleBlock;
    for (size_t i = 0; i < gx.texCoordScales.size(); ++i) {
      scaleBlock[i] = Vec4<f32>{static_cast<f32>(gx.texCoordScales[i].scaleS) + 1.0f,
                                static_cast<f32>(gx.texCoordScales[i].scaleT) + 1.0f, 0.0f, 0.0f};
    }
    buf.append(scaleBlock.data(), sizeof(scaleBlock));
  }
  if (info.usedIndTexMtxs.any()) {
    for (u32 i = 0; i < MaxIndTexMtxs; ++i) {
      const auto& mtx = gx.indTexMtxs[i];
      buf.append(Vec4{mtx.mtx.m0.x, mtx.mtx.m0.y, mtx.mtx.m1.x, mtx.mtx.m1.y});
      buf.append(Vec4{mtx.mtx.m2.x, mtx.mtx.m2.y, std::exp2f(mtx.scaleExp), 0.0f});
    }
  }
  // RL-NX (Stage118): Iterate only set bits of sampledTextures.
  for (unsigned m = static_cast<unsigned>(info.sampledTextures.to_ulong()); m != 0; m &= m - 1u) {
    const int i = __builtin_ctz(m);
    buf.append(textureValues ? (*textureValues)[i] : texture_size_bias(gx.textures[i], gx)); // RL-NX: Frozen resource metadata on native workers.
  }
}

template<bool OwnerCaches, typename Writer> // RL-NX (Stage78): Immutable inputs; cache mutation only on compatibility owner.
static void fill_uniform_state(Writer& buf, const ShaderInfo& info, const GXState& gx, const std::array<Vec4<f32>, MaxTextures>* textureValues = nullptr) noexcept {
  buf.reserve_extra(info.uniformSize);

  // RL-NX (Stage117): Batch 4 viewport floats into a single 16B write.
  const float vp4[4] = {gx.renderViewport.width, gx.renderViewport.height,
                        gx.logicalViewport.width, gx.logicalViewport.height};
  buf.append(vp4, sizeof(vp4));
  if (info.lineMode != 0) {
    if (info.lineMode == 3) { // GX_POINTS
      buf.template append<f32>(static_cast<f32>(gx.pointSize) / 6.f);
      buf.template append<f32>(1.0f);
      buf.template append<f32>(tex_offset(gx.pointTexOffset));
      buf.template append<u32>(point_texcoord_mask(gx));
    } else { // GX_LINES / GX_LINESTRIP
      buf.template append<f32>(static_cast<f32>(gx.lineWidth) / 6.f);
      buf.template append<f32>(gx.lineHalfAspect ? 0.5f : 1.f);
      buf.template append<f32>(tex_offset(gx.lineTexOffset));
      buf.template append<u32>(line_texcoord_mask(gx));
    }
  }
  if constexpr (OwnerCaches) {
    buf.append(draw_projection_owner(gx)); // RL-NX (Stage152): cached projection on projGen.
  } else {
    buf.append(draw_projection(gx));
  }
  buf.append(draw_depth_range(gx));
  if (info.zFreeze) {
    buf.append(gx.zFreezePlane);
  }
  if (info.nbtCache) {
    buf.append(gx.nbtCache[0]);
    buf.append(gx.nbtCache[1]);
  }

  // RL-NX (Stage148): pool shaders carry the 31 storage word offsets instead of the matrices.
  // Only the FIFO owner may append storage; a worker reaching a pool shader is a layout error.
  if (info.mtxPool) {
    if constexpr (OwnerCaches) {
      (void)owner_matrices(gx);
      alignas(16) u32 index[32];
      pool_index(index, gfx::current_frame(), false);
      buf.append(index, kPoolIndexBytes);
    } else {
      Log.fatal("matrix pool shader reached a non-owner uniform writer");
    }
  } else
  // RL-NX (Stage106/121/122): Unified contiguous 1488B matrix block (pos + tex + id + nrm) copied in 1 memcpy instead of 4.
  if constexpr (OwnerCaches) {
    const auto& s_mtxBlock = owner_matrices(gx);
    buf.append(&s_mtxBlock, sizeof(s_mtxBlock));
  } else {
    if constexpr (std::is_same_v<Writer, gfx::UniformWriter>) {
      auto* posDst = buf.alloc(sizeof(Mat3x4<float>) * MaxPnMtx);
      for (int i = 0; i < MaxPnMtx; i++) std::memcpy(posDst + size_t(i) * sizeof(Mat3x4<float>), &gx.pnMtx[i].pos, sizeof(Mat3x4<float>));
    } else {
      std::array<Mat3x4<float>, MaxPnMtx> posBlock;
      for (int i = 0; i < MaxPnMtx; i++) posBlock[i] = gx.pnMtx[i].pos;
      buf.append(posBlock.data(), sizeof(posBlock));
    }
    buf.append(gx.texMtxs.data(), sizeof(gx.texMtxs));
    static constexpr Mat3x4<float> kIdentityPosMtx{{1.f, 0.f, 0.f, 0.f}, {0.f, 1.f, 0.f, 0.f}, {0.f, 0.f, 1.f, 0.f}};
    buf.append(&kIdentityPosMtx, sizeof(kIdentityPosMtx));
    if constexpr (std::is_same_v<Writer, gfx::UniformWriter>) {
      auto* nrmDst = buf.alloc(sizeof(Mat3x4<float>) * MaxPnMtx);
      for (int i = 0; i < MaxPnMtx; i++) std::memcpy(nrmDst + size_t(i) * sizeof(Mat3x4<float>), &gx.pnMtx[i].nrm, sizeof(Mat3x4<float>));
    } else {
      std::array<Mat3x4<float>, MaxPnMtx> nrmBlock;
      for (int i = 0; i < MaxPnMtx; i++) nrmBlock[i] = gx.pnMtx[i].nrm;
      buf.append(nrmBlock.data(), sizeof(nrmBlock));
    }
  }

  fill_material<OwnerCaches>(buf, info, gx, textureValues);
}
// RL-NX: Original owner-only callers retain existing cache controls and output bytes.
template<typename Writer> static void fill_uniform(Writer& writer, const ShaderInfo& info) noexcept {
  fill_uniform_state<true>(writer, info, g_gxState);
}
// RL-NX: Native scene preparation writes its reserved span without global GX access.
void write_uniform(gfx::UniformWriter& writer, const GXState& state, const ShaderInfo& info) noexcept {
  fill_uniform_state<false>(writer, info, state);
}


gfx::Range build_uniform(const ShaderInfo& info, u32& materialOffset, bool mtxOnly) noexcept { // RL-NX (Stage154)
  ZoneScoped;
  // RL-NX (Stage132): Frame-local 64-entry uniform-range dedup cache for the common path
  // (!usesPTTexMtx && !usedIndTexMtxs && !zFreeze && !nbtCache && lineMode == 0).
  // Exact key compare on generation counters + scalar uniform inputs reuses the already-written
  // GPU uniform Range with zero fill_uniform_state / memmove work.
  // RL-NX (Stage132/156b): Frame-local 64-entry uniform-range dedup cache (includes usesPTTexMtx via ptTexMtxGen).
  const bool cacheable = !info.usedIndTexMtxs.any() && !info.zFreeze &&
                         !info.nbtCache && info.lineMode == 0;
  struct UniformKey {
    u64 layoutBits = 0;
    u64 projGen = 0, posMtxGen = 0, texMtxGen = 0, nrmMtxGen = 0, texScaleGen = 0;
    u64 fogGen = 0, lightsGen = 0, ptTexMtxGen = 0; // RL-NX (Stage156b)
    u32 vp[8]{}; // rvp.left, rvp.w, rvp.h, lvp.left, lvp.w, lvp.h, lvp.znear, lvp.zfar
    u32 lightMasks[4]{};
    u64 scalarHash = 0; // exact hash of active colorRegs/kcolors/amb/mat/texSizeBias
    u32 scalarLen = 0;
    u32 chanSrcMask = 0;
    std::array<u32, 64> scalarWords; // up to 16 Vec4s (256B) exact comparison
    // Stage 144. The split material excludes only dynamic matrix generations
    // and the hash derived from them. Compare the remaining inputs in place.
    bool sameMaterial(const UniformKey& o) const noexcept {
      return layoutBits == o.layoutBits && texScaleGen == o.texScaleGen &&
             fogGen == o.fogGen && lightsGen == o.lightsGen && ptTexMtxGen == o.ptTexMtxGen &&
             scalarLen == o.scalarLen && chanSrcMask == o.chanSrcMask &&
             std::memcmp(vp, o.vp, sizeof(vp)) == 0 &&
             std::memcmp(lightMasks, o.lightMasks, sizeof(lightMasks)) == 0 &&
             (scalarLen == 0 || std::memcmp(scalarWords.data(), o.scalarWords.data(), scalarLen * sizeof(u32)) == 0);
    }
    bool operator==(const UniformKey& o) const noexcept {
      return scalarHash == o.scalarHash && projGen == o.projGen && posMtxGen == o.posMtxGen &&
             texMtxGen == o.texMtxGen && nrmMtxGen == o.nrmMtxGen && sameMaterial(o);
    }
    void assignActive(const UniformKey& o) noexcept {
      layoutBits = o.layoutBits;
      projGen = o.projGen;
      posMtxGen = o.posMtxGen;
      texMtxGen = o.texMtxGen;
      nrmMtxGen = o.nrmMtxGen;
      fogGen = o.fogGen;
      lightsGen = o.lightsGen;
      ptTexMtxGen = o.ptTexMtxGen;
      texScaleGen = o.texScaleGen;
      scalarHash = o.scalarHash;
      chanSrcMask = o.chanSrcMask;
      scalarLen = o.scalarLen;
      std::memcpy(vp, o.vp, sizeof(o.vp));
      std::memcpy(lightMasks, o.lightMasks, sizeof(o.lightMasks));
      if (o.scalarLen) {
        std::memcpy(scalarWords.data(), o.scalarWords.data(), o.scalarLen * sizeof(u32));
      }
    }
  };
  materialOffset = UINT32_MAX;
  struct UniformSlot {
    u32 material = UINT32_MAX;
    u32 frame = UINT32_MAX;
    UniformKey key{};
    gfx::Range range{};
  };
  constexpr size_t kUniformCacheSlots = 64;
  static std::array<UniformSlot, kUniformCacheSlots> s_uCache{};
  // RL-NX (Stage133): posMtxGen is monotonic; if current posMtxGen exceeds the max ever inserted in this frame,
  // a cache lookup cannot possibly hit — skip key construction and hash completely.
  static u32 s_uCacheMaxGenFrame = UINT32_MAX;
  static u64 s_uCacheMaxPosMtxGen = 0;

  // RL-NX (Stage134): Avoid zero-initializing 256B scalarWords on every draw; initialize only active fields.
  UniformKey ukey;
  ukey.scalarLen = 0;
  size_t uSlotIdx = 0;
  const u32 curFrame = gfx::current_frame();
#ifdef __SWITCH__
  // RL-NX (Stage137/154): Hoist SplitCache/Prefix138/Tail138 above UniformKey so the mtxOnly fast path
  // can bypass UniformKey construction, texture_size_bias, hashing, s_uCache probe, and 96B header rebuild
  // on consecutive draws whose only change is posMtx/nrmMtx/texMtx (~2,417 Hoth terrain tiles/frame).
  struct SplitCache {
    u32 donor = UINT32_MAX;
    size_t writeLength = 0;
    UniformKey key{};
    u32 frame = UINT32_MAX;
    gfx::Range range{};
    u64 revision = 0;
    size_t length = 0;
    const u8* base = nullptr; // RL-NX (Stage148): ownerBlock or poolBlock, for emit.
    bool pool = false;        // RL-NX (Stage154)
    bool mtxOnlyValid = false;// RL-NX (Stage154): true iff last matches the immediately preceding uniform.
  };
  static SplitCache last;
  struct Prefix138 {
    u32 frame=UINT32_MAX;
    u64 revision=0;
    uint8_t header[96]{};
    gfx::Range range{};
    bool pool=false; // RL-NX (Stage148): a prefix serves only its own layout.
    bool headerSyncedToLast=false; // RL-NX (Stage164): skip 96B memcpy in mtxOnly when already synced.
  };
  static Prefix138 prefix;
  struct Tail138 {
    u32 frame=UINT32_MAX, donor=UINT32_MAX;
    size_t length=0;
    bool pool=false; // RL-NX (Stage148): a donor serves only its own layout.
    uint8_t bytes[1024]; // RL-NX (Stage164/166): keep tails[16] at 16 KB (L1D-resident); reverted 392B UniformKey bloat.
  };
  static Tail138 tails[16];
  static bool rejected = false;

  if (mtxOnly && cacheable && !rejected && s136::on(s136::Split) && s136::on(s136::Pack) &&
      !s136::on(s136::Detail) && s_uniformDirect.load(std::memory_order_relaxed) &&
      last.mtxOnlyValid && last.frame == curFrame && last.donor != UINT32_MAX &&
      last.pool == info.mtxPool && last.length && last.length <= info.uniformSize) [[likely]] {
    const auto& gx = g_gxState;
    const u64 layoutBits = info.uniformLayoutBits; // RL-NX (Stage164): precomputed
    const u64 fogGen = info.usesFog ? gx.fogGen : 0u;
    const u64 lightsGen = info.lightingEnabled ? gx.lightsGen : 0u;
    const u64 ptTexMtxGen = info.usesPTTexMtx.any() ? gx.ptTexMtxGen : 0u;
    if (last.key.layoutBits == layoutBits && gx.projGen == last.key.projGen &&
        gx.texScaleGen == last.key.texScaleGen && fogGen == last.key.fogGen &&
        lightsGen == last.key.lightsGen && ptTexMtxGen == last.key.ptTexMtxGen) [[likely]] {
      constexpr size_t header = 16 + sizeof(Mat4x4<float>) + sizeof(Vec4<f32>);
      constexpr size_t dynamicFull = header + sizeof(UnifiedMtxBlock);
      const bool pool = info.mtxPool;
      u8* const base = pool ? reinterpret_cast<u8*>(&poolBlock) : reinterpret_cast<u8*>(&ownerBlock);
      const size_t dynamic = pool ? header + kPoolIndexBytes : dynamicFull;
      s136::add(s136::SplitCalls);
      s136::add(s136::TailHits);
      const auto& matrices = owner_matrices(gx, true);
      // RL-NX (Stage162): Write directly into mapped GPU uniform memory via reserve_uniform(),
      // eliminating indirect UniformFill callback + 128B poolBlock.index double-copy.
      if (pool) pool_index(nullptr, curFrame, true);
      last.key.posMtxGen = gx.posMtxGen;
      last.key.texMtxGen = gx.texMtxGen;
      last.key.nrmMtxGen = gx.nrmMtxGen;
      if (s_uCacheMaxGenFrame != curFrame) {
        s_uCacheMaxGenFrame = curFrame;
        s_uCacheMaxPosMtxGen = gx.posMtxGen;
      } else if (gx.posMtxGen > s_uCacheMaxPosMtxGen) {
        s_uCacheMaxPosMtxGen = gx.posMtxGen;
      }
      if (last.revision == matrixRevision && last.range.size >= dynamic) {
        materialOffset = last.donor;
        gfx::Range r = last.range;
        r.size = dynamic;
        s136::add(s136::RangeHits);
        s136::add(s136::Avoided, last.length);
        return r;
      }
      if (prefix.frame == curFrame && prefix.pool == pool && prefix.range.size >= dynamic &&
          prefix.revision == matrixRevision && !std::memcmp(prefix.header, base, header)) {
        materialOffset = last.donor;
        gfx::Range r = prefix.range;
        r.size = dynamic;
        last.revision = matrixRevision;
        last.range = r;
        s136::note138(s136::Prefix, dynamic);
        s136::add(s136::Avoided, last.length);
        return r;
      }
      if (uint8_t* dst = gfx::reserve_uniform(dynamic, last.range)) [[likely]] {
        if (pool) {
          std::memcpy(dst, poolBlock.header, header);
          std::memcpy(dst + header, s_poolWord.data(), kPoolIndexBytes);
        } else {
          std::memcpy(dst, base, dynamic);
        }
        s136::add(s136::MatrixWritten, pool ? kPoolIndexBytes : sizeof(matrices));
        s136::add(s136::Avoided, last.length - dynamic);
        materialOffset = last.donor;
        last.revision = matrixRevision;
        if (prefix.frame != curFrame || prefix.pool != pool || !prefix.headerSyncedToLast) {
          std::memcpy(prefix.header, base, header);
          prefix.headerSyncedToLast = true;
        }
        prefix.frame = curFrame;
        prefix.revision = matrixRevision;
        prefix.pool = pool;
        prefix.range = last.range;
        return last.range;
      }
    }
  }
#endif
  bool useCache = cacheable;
  const bool canHit = useCache && (s_uCacheMaxGenFrame == curFrame && g_gxState.posMtxGen <= s_uCacheMaxPosMtxGen);
  std::array<Vec4<f32>, MaxTextures> texVals; // RL-NX (Stage152): reuse texture_size_bias values in fill_material.
  bool hasTexVals = false;
  if (useCache) {
    const auto& gx = g_gxState;
    const u64 layoutBits = info.uniformLayoutBits; // RL-NX (Stage164): precomputed
    ukey.layoutBits = layoutBits;
    const u64 lTev = layoutBits & 0xFu;
    const u64 sChan = (layoutBits >> 4) & 0xFu;
    const u64 sKCol = (layoutBits >> 8) & 0xFu;
    const u64 sTex = (layoutBits >> 12) & 0xFFu;
    ukey.projGen = gx.projGen;
    ukey.posMtxGen = gx.posMtxGen;
    ukey.texMtxGen = gx.texMtxGen;
    ukey.nrmMtxGen = gx.nrmMtxGen;
    ukey.texScaleGen = gx.texScaleGen;
    ukey.fogGen = info.usesFog ? gx.fogGen : 0u;
    ukey.lightsGen = info.lightingEnabled ? gx.lightsGen : 0u;
    ukey.ptTexMtxGen = info.usesPTTexMtx.any() ? gx.ptTexMtxGen : 0u; // RL-NX (Stage156b)
    const float vpF[8] = {gx.renderViewport.left, gx.renderViewport.width, gx.renderViewport.height,
                          gx.logicalViewport.left, gx.logicalViewport.width, gx.logicalViewport.height,
                          gx.logicalViewport.znear, gx.logicalViewport.zfar};
    std::memcpy(ukey.vp, vpF, sizeof(vpF));
    if (info.lightingEnabled) {
      ukey.lightMasks[0] = static_cast<u32>(gx.colorChannelState[0].lightMask.to_ulong());
      ukey.lightMasks[1] = static_cast<u32>(gx.colorChannelState[1].lightMask.to_ulong());
      ukey.lightMasks[2] = static_cast<u32>(gx.colorChannelState[2].lightMask.to_ulong());
      ukey.lightMasks[3] = static_cast<u32>(gx.colorChannelState[3].lightMask.to_ulong());
    } else {
      std::memset(ukey.lightMasks, 0, sizeof(ukey.lightMasks));
    }
    auto pushVec4 = [&](const Vec4<f32>& v) {
      if (ukey.scalarLen + 4 <= ukey.scalarWords.size()) {
        std::memcpy(&ukey.scalarWords[ukey.scalarLen], &v, 16);
        ukey.scalarLen += 4;
      } else {
        useCache = false;
      }
    };
    for (unsigned m = static_cast<unsigned>(lTev); m != 0; m &= m - 1u) {
      pushVec4(gx.colorRegs[__builtin_ctz(m)]);
    }
    u32 csm = 0;
    for (unsigned m = static_cast<unsigned>(sChan); m != 0; m &= m - 1u) {
      const int i = __builtin_ctz(m);
      const auto& ccc = gx.colorChannelConfig[i];
      const auto& ccs = gx.colorChannelState[i];
      if (ccc.lightingEnabled && ccc.ambSrc == GX_SRC_REG) { pushVec4(ccs.ambColor); csm |= 1u << (i * 4 + 0); }
      if (ccc.matSrc == GX_SRC_REG) { pushVec4(ccs.matColor); csm |= 1u << (i * 4 + 1); }
      const auto& ccca = gx.colorChannelConfig[i + GX_ALPHA0];
      const auto& ccsa = gx.colorChannelState[i + GX_ALPHA0];
      if (ccca.lightingEnabled && ccca.ambSrc == GX_SRC_REG) { pushVec4(ccsa.ambColor); csm |= 1u << (i * 4 + 2); }
      if (ccca.matSrc == GX_SRC_REG) { pushVec4(ccsa.matColor); csm |= 1u << (i * 4 + 3); }
    }
    ukey.chanSrcMask = csm;
    for (unsigned m = static_cast<unsigned>(sKCol); m != 0; m &= m - 1u) {
      pushVec4(gx.kcolors[__builtin_ctz(m)]);
    }
    for (unsigned m = static_cast<unsigned>(sTex); m != 0; m &= m - 1u) {
      const u32 idx = static_cast<u32>(__builtin_ctz(m));
      const Vec4<f32> tv = texture_size_bias(gx.textures[idx], gx);
      texVals[idx] = tv; // RL-NX (Stage152): save to avoid recomputing in fill_material.
      pushVec4(tv);
    }
    hasTexVals = true;
    if (useCache) {
      u64 sh = ukey.layoutBits ^ (ukey.posMtxGen * 0x9E3779B97F4A7C15ull) ^ (ukey.texMtxGen * 0xBF58476D1CE4E5B9ull) ^
               (ukey.nrmMtxGen * 0x94D049BB133111EBull) ^ (ukey.projGen << 7) ^ (ukey.lightsGen << 13) ^
               (ukey.fogGen << 19) ^ (ukey.texScaleGen << 23) ^ (ukey.ptTexMtxGen * 0x517CC1B727220A95ull); // RL-NX (Stage156b)
      for (u32 k = 0; k < ukey.scalarLen; k += 2) {
        u64 w = u64(ukey.scalarWords[k]) | (u64(ukey.scalarWords[k + 1]) << 32);
        sh ^= w;
        sh *= 0x9E3779B97F4A7C15ull;
      }
#ifdef __SWITCH__
      // RL-NX (Stage136): compare consecutive cacheable keys before the
      // matrix-dependent hash is written. Never affect cache decisions.
      if(s136::on(s136::Detail)) {
        static UniformKey prev{};
        static u32 frame136=UINT32_MAX;
        s136::add(s136::UniformKeys);
        if(frame136==curFrame && !(prev==ukey)) {
          UniformKey changed; changed.assignActive(prev);
          changed.projGen=ukey.projGen;
          changed.posMtxGen=ukey.posMtxGen;
          changed.texMtxGen=ukey.texMtxGen;
          changed.nrmMtxGen=ukey.nrmMtxGen;
          if(changed==ukey) s136::add(s136::MatrixOnly);
        }
        prev.assignActive(ukey);
        frame136=curFrame;
      }
#endif
      ukey.scalarHash = sh;
      uSlotIdx = static_cast<size_t>((sh ^ (sh >> 16) ^ (sh >> 32)) & (kUniformCacheSlots - 1));
      if (canHit) {
        const auto& slot = s_uCache[uSlotIdx];
        if (slot.frame == curFrame && slot.key == ukey) [[likely]] {
#ifdef __SWITCH__
          last.mtxOnlyValid = false; // RL-NX (Stage154): s_uCache hit may have a different material than last.
#endif
          materialOffset = slot.material;
          return slot.range;
        }
      }
      if (s_uCacheMaxGenFrame != curFrame) {
        s_uCacheMaxGenFrame = curFrame;
        s_uCacheMaxPosMtxGen = ukey.posMtxGen;
      } else if (ukey.posMtxGen > s_uCacheMaxPosMtxGen) {
        s_uCacheMaxPosMtxGen = ukey.posMtxGen;
      }
    }
  }

  gfx::Range range{};
  bool filled = false;
#ifdef __SWITCH__
  // Stage137: two GPU views. Keep the full material donor alive for this
  // recording frame only. Never chain donors through truncated allocations.
  if (useCache && s136::on(s136::Split) && s_uniformDirect.load(std::memory_order_relaxed)) {
    if (!rejected) {
      const auto& gx = g_gxState;
      // The cacheable path excludes line/point, Z freeze, NBT and post/indirect
      // matrices. Its dynamic prefix is viewport + projection + depth + matrices.
      constexpr size_t header = 16 + sizeof(Mat4x4<float>) + sizeof(Vec4<f32>);
      constexpr size_t dynamicFull = header + sizeof(UnifiedMtxBlock);
      static_assert(header == 96 && dynamicFull < MaxUniformSize);
      // RL-NX (Stage148): a pool shader's dynamic prefix is the header plus the 128-byte offset
      // table, held in poolBlock. Everything below addresses the block through base.
      const bool pool = info.mtxPool;
      u8* const base = pool ? reinterpret_cast<u8*>(&poolBlock) : reinterpret_cast<u8*>(&ownerBlock);
      const size_t dynamic = pool ? header + kPoolIndexBytes : dynamicFull;
      u8* const materialDst = base + dynamic;
      const bool fast138 = s136::on(s136::Stage138) && s136::on(s136::Pack);
      const bool detailOn = s136::on(s136::Detail);
      auto& tail = tails[(ukey.layoutBits ^ (ukey.layoutBits >> 32) ^ ukey.lightsGen ^
                          (ukey.scalarLen ? ukey.scalarWords[0] >> 16 : 0)) & 15];
      const bool same = last.frame == curFrame && last.length && last.key.sameMaterial(ukey);
      s136::add(s136::SplitCalls);
      if (!same) {
        last.donor = UINT32_MAX;
        last.key.assignActive(ukey);
        last.frame = curFrame;
        last.range = {};
        gfx::UniformWriter material(materialDst, MaxUniformSize - dynamic);
        fill_material<true>(material, info, gx, hasTexVals ? &texVals : nullptr); // RL-NX (Stage152)
        last.length = dynamic + material.size();
      } else {
        s136::add(s136::TailHits);
      }
      // RL-NX: Stage 146. Only a possible full hit needs the old header for comparison.
      const auto& matrices = owner_matrices(gx,same || fast138);
      // RL-NX (Stage148/152/164): Only copy s_poolWord into poolBlock.index in Detail validation mode;
      // normal path writes s_poolWord directly into mapped GPU uniform memory via reserve_uniform().
      if (pool) pool_index(detailOn ? poolBlock.index : nullptr, curFrame, true);
      const bool compareHeader = same && last.range.size == last.length && last.revision == matrixRevision;
      alignas(16) uint8_t scratchHeader[header];
      auto* head = compareHeader ? scratchHeader : base;
      gfx::UniformWriter hw(head, header);
      const float vp[4] = {gx.renderViewport.width, gx.renderViewport.height,
                           gx.logicalViewport.width, gx.logicalViewport.height};
      hw.append(vp,sizeof(vp));
      hw.append(draw_projection_owner(gx)); // RL-NX (Stage152): cached projection on projGen.
      hw.append(draw_depth_range(gx));
      const bool hit = compareHeader && std::memcmp(base,head,header)==0;
      if (!hit) {
        last.range = {};
        if (compareHeader) std::memcpy(base,head,header);
        last.revision = matrixRevision;
        prefix.headerSyncedToLast = false;
      }

      // Validate against the unchanged serializer in detail mode. Any difference
      // permanently returns this process to the original path before submission.
      if (detailOn) {
        alignas(16) static uint8_t reference[MaxUniformSize];
        gfx::UniformWriter writer(reference,sizeof(reference));
        fill_uniform(writer,info);
        s136::add(s136::Checked);
        if (writer.size()!=last.length || std::memcmp(reference,base,last.length)!=0) {
          s136::add(s136::Mismatches);
          rejected = true;
          last.range = {};
        }
      }
      if (!rejected && last.length <= info.uniformSize) {
        if (hit) {
          s136::add(s136::RangeHits);
          s136::add(s136::Avoided,last.length);
          range = last.range;
          last.pool = pool;         // RL-NX (Stage154)
          last.mtxOnlyValid = true; // RL-NX (Stage154)
          filled = true;
        }
        last.base = base;
        const size_t tailBytes=last.length-dynamic;
        // Indexing only selects a candidate. Exact byte equality is mandatory.
        if (fast138 && !filled && last.donor==UINT32_MAX && tail.frame==curFrame && tail.pool==pool &&
            tail.length==last.length && tailBytes <= sizeof(tail.bytes) &&
            !std::memcmp(tail.bytes,materialDst,tailBytes))
          last.donor=tail.donor;
        const bool reuse = s136::on(s136::Pack) && last.donor != UINT32_MAX && (same || fast138);
        if (fast138 && reuse && !filled && prefix.frame==curFrame && prefix.pool==pool && prefix.range.size>=dynamic &&
            prefix.revision==matrixRevision && !std::memcmp(prefix.header,head,header)) {
          range=prefix.range;
          range.size=dynamic;
          materialOffset=last.donor;
          last.pool = pool;         // RL-NX (Stage154)
          last.mtxOnlyValid = true; // RL-NX (Stage154)
          prefix.headerSyncedToLast = true;
          filled=true;
          s136::note138(s136::Prefix,dynamic);
          s136::add(s136::Avoided,last.length);
        }
        last.writeLength = reuse ? dynamic : last.length;
        // RL-NX (Stage164): Direct gfx::reserve_uniform() replaces indirect try_fill_uniform() + 128B double-copy.
        if (!filled) {
          if (uint8_t* dst = gfx::reserve_uniform(last.writeLength, last.range)) [[likely]] {
            if (pool) {
              std::memcpy(dst, poolBlock.header, header);
              std::memcpy(dst + header, s_poolWord.data(), kPoolIndexBytes);
              if (!reuse && tailBytes > 0) {
                std::memcpy(dst + dynamic, materialDst, tailBytes);
              }
            } else {
              std::memcpy(dst, base, last.writeLength);
            }
            s136::add(s136::MatrixWritten,pool ? kPoolIndexBytes : sizeof(matrices));
            if (reuse) {
              materialOffset = last.donor;
              s136::add(s136::Avoided,last.length-dynamic);
            } else {
              last.donor = last.range.offset;
              if(fast138 && tailBytes <= sizeof(tail.bytes)) {
                tail.frame=curFrame;
                tail.donor=last.donor;
                tail.length=last.length;
                tail.pool=pool;
                std::memcpy(tail.bytes,materialDst,tailBytes);
              }
              s136::add(s136::MaterialWritten,last.length-dynamic);
            }
            if(fast138) {
              prefix.frame=curFrame;
              prefix.revision=matrixRevision;
              prefix.pool=pool;
              prefix.range=last.range;
              std::memcpy(prefix.header,head,header);
              prefix.headerSyncedToLast = true;
            }
            range = last.range;
            last.pool = pool;         // RL-NX (Stage154)
            last.mtxOnlyValid = true; // RL-NX (Stage154)
            filled = true;
          }
        }
      }
    }
  }
  if (!filled) last.mtxOnlyValid = false; // RL-NX (Stage154): fallback path may diverge from SplitCache.
#endif

  // RL-NX: Fill the existing byte serializer directly into its final frame allocation.
  if (!filled && s_uniformDirect.load(std::memory_order_relaxed)) {
    const auto fill = [](gfx::UniformWriter& writer, const void* context) noexcept {
      fill_uniform(writer, *static_cast<const ShaderInfo*>(context));
    };
    if (gfx::try_fill_uniform(info.uniformSize, fill, &info, range)) {
      filled = true;
      static uint64_t s_uBatchCalls = 0, s_uBatchBytes = 0;
      ++s_uBatchCalls;
      s_uBatchBytes += range.size;
      if ((s_uBatchCalls & 255u) == 0) {
        s_uniformCalls.fetch_add(s_uBatchCalls, std::memory_order_relaxed);
        s_uniformBytes.fetch_add(s_uBatchBytes, std::memory_order_relaxed);
        s_uBatchCalls = 0;
        s_uBatchBytes = 0;
      }
    } else {
      s_uniformFallbacks.fetch_add(1, std::memory_order_relaxed);
    }
  }
  if (!filled) {
    static ByteBuffer buf;
    buf.clear();
    fill_uniform(buf, info);
    range = gfx::push_uniform(buf.data(), buf.size());
  }
  if (useCache && range.size != 0) {
    // RL-NX (Stage134): Copy only active scalarWords prefix instead of full 408B struct memmove.
    auto& dst = s_uCache[uSlotIdx];
    dst.frame = curFrame;
    dst.range = range;
    dst.material = materialOffset;
    dst.key.assignActive(ukey);
  }
  return range;
}

namespace {
// The ubershader's uniform block: the Uniform struct in uber.cpp, byte for byte.
struct UberUniform {
  f32 renderViewport[2];
  f32 logicalViewport[2];
  f32 line[3]; // line width / point size, line aspect, texcoord offset
  u32 lineMask;
  Mat4x4<float> proj;
  Vec4<f32> depthRange;
  Vec4<f32> zfreezePlane;
  Mat3x4<float> postexMtx[MaxPnMtx + MaxTexMtx + 1];
  Mat3x4<float> nrmMtx[MaxPnMtx];
  Mat3x4<float> tcgPost[MaxTexCoord];
  Light lights[GX::MaxLights];
  Vec4<f32> tevRegs[MaxTevRegs];
  Vec4<f32> kcolors[MaxKColors];
  Vec4<f32> chanAmb[MaxColorChannels];
  Vec4<f32> chanMat[MaxColorChannels];
  Fog fog;
  Vec4<f32> texcoordScale[MaxTexCoord];
  Vec4<f32> indMtx[MaxIndTexMtxs * 2];
  Vec4<f32> texSizeBias[MaxTextures];
  u32 stages[MaxTevStages][4];
  u32 tcgs[MaxTexCoord][4];
  u32 attrs[24];
  u32 chans[4];
  u32 indStages[4];
  u32 counts[4];
  u32 flags[4];
  Vec4<f32> nbtCache[2]; // GXState::nbtCache
};
static_assert(offsetof(UberUniform, proj) == 32);
static_assert(offsetof(UberUniform, postexMtx) == 128);
static_assert(offsetof(UberUniform, lights) == 2000);
static_assert(offsetof(UberUniform, fog) == 2896);
static_assert(offsetof(UberUniform, stages) == 3328);
static_assert(offsetof(UberUniform, flags) == 3856);
static_assert(offsetof(UberUniform, nbtCache) == 3872);
static_assert(sizeof(UberUniform) == 3904);
static_assert(sizeof(UberUniform) <= MaxUniformSize);

// The specialized shaders wrap TEV inputs that may hold values outside 0-1 (a register whose last
// write was not clamped) like the hardware's 8 bits; these follow which registers are clamped.
bool uber_color_arg_normalized(GXTevColorArg arg, const std::array<bool, MaxTevRegs>& color,
                               const std::array<bool, MaxTevRegs>& alpha) noexcept {
  switch (arg) {
  case GX_CC_CPREV:
    return color[GX_TEVPREV];
  case GX_CC_APREV:
    return alpha[GX_TEVPREV];
  case GX_CC_C0:
    return color[GX_TEVREG0];
  case GX_CC_A0:
    return alpha[GX_TEVREG0];
  case GX_CC_C1:
    return color[GX_TEVREG1];
  case GX_CC_A1:
    return alpha[GX_TEVREG1];
  case GX_CC_C2:
    return color[GX_TEVREG2];
  case GX_CC_A2:
    return alpha[GX_TEVREG2];
  default:
    return true;
  }
}

bool uber_alpha_arg_normalized(GXTevAlphaArg arg, const std::array<bool, MaxTevRegs>& alpha) noexcept {
  switch (arg) {
  case GX_CA_APREV:
    return alpha[GX_TEVPREV];
  case GX_CA_A0:
    return alpha[GX_TEVREG0];
  case GX_CA_A1:
    return alpha[GX_TEVREG1];
  case GX_CA_A2:
    return alpha[GX_TEVREG2];
  default:
    return true;
  }
}

bool uber_stage_samples(const TevStage& stage) noexcept {
  if (stage.texMapId == GX_TEXMAP_NULL) {
    return false;
  }
  const auto& c = stage.colorPass;
  const auto& a = stage.alphaPass;
  return c.a == GX_CC_TEXC || c.a == GX_CC_TEXA || c.b == GX_CC_TEXC || c.b == GX_CC_TEXA || c.c == GX_CC_TEXC ||
         c.c == GX_CC_TEXA || c.d == GX_CC_TEXC || c.d == GX_CC_TEXA || a.a == GX_CA_TEXA || a.b == GX_CA_TEXA ||
         a.c == GX_CA_TEXA || a.d == GX_CA_TEXA;
}

u32 uber_tev_op(const TevOp& o) noexcept {
  return (static_cast<u32>(o.op) & 15) | (static_cast<u32>(o.bias) & 3) << 4 | (static_cast<u32>(o.scale) & 3) << 6 |
         static_cast<u32>(o.clamp) << 8 | (static_cast<u32>(o.outReg) & 3) << 9;
}
} // namespace

template<bool OwnerCaches> // RL-NX (Stage78): No static scratch or implicit state on workers.
static void fill_uber_uniform(UberUniform& u, const ShaderConfig& config, const ShaderInfo& info, const GXState& gx, const std::array<Vec4<f32>, MaxTextures>* textureValues = nullptr) noexcept {
  u = {};
  u.renderViewport[0] = gx.renderViewport.width;
  u.renderViewport[1] = gx.renderViewport.height;
  u.logicalViewport[0] = gx.logicalViewport.width;
  u.logicalViewport[1] = gx.logicalViewport.height;
  if (config.lineMode == 3) { // GX_POINTS
    u.line[0] = static_cast<f32>(gx.pointSize) / 6.f;
    u.line[1] = 1.f;
    u.line[2] = tex_offset(gx.pointTexOffset);
    u.lineMask = point_texcoord_mask(gx);
  } else if (config.lineMode != 0) { // GX_LINES / GX_LINESTRIP
    u.line[0] = static_cast<f32>(gx.lineWidth) / 6.f;
    u.line[1] = gx.lineHalfAspect ? 0.5f : 1.f;
    u.line[2] = tex_offset(gx.lineTexOffset);
    u.lineMask = line_texcoord_mask(gx);
  }
  u.proj = draw_projection(gx);
  u.depthRange = draw_depth_range(gx);
  u.zfreezePlane = gx.zFreezePlane;
  for (u32 i = 0; i < MaxPnMtx; ++i) {
    u.postexMtx[i] = gx.pnMtx[i].pos;
    u.nrmMtx[i] = gx.pnMtx[i].nrm;
  }
  for (u32 i = 0; i < MaxTexMtx; ++i) {
    u.postexMtx[MaxPnMtx + i] = gx.texMtxs[i];
  }
  u.postexMtx[MaxPnMtx + MaxTexMtx] = Mat3x4<float>{{1.f, 0.f, 0.f, 0.f}, {0.f, 1.f, 0.f, 0.f}, {0.f, 0.f, 1.f, 0.f}};
  // RL-NX: Worker normalization has no shared cache or counter writes.
  if constexpr (!OwnerCaches) {
    for (u32 i=0;i<GX::MaxLights;++i) u.lights[i]=normalize_light_dir(gx.lights[i]);
  } else {
  // RL-NX: The uber shader uses the identical byte-preserving direction cache and original fallback.
  const bool cache=s_lightCache.load(std::memory_order_relaxed);
  uint64_t lightHits=0;
  for (u32 i = 0; i < GX::MaxLights; ++i) {
    bool hit=false;
    u.lights[i]=s_lightDirections.get(gx.lights[i],i,cache,normalize_light_dir,hit);
    lightHits+=hit;
  }
  if(cache) { s_lightHits.fetch_add(lightHits,std::memory_order_relaxed); s_lightMisses.fetch_add(GX::MaxLights-lightHits,std::memory_order_relaxed); }
  }
  for (u32 i = 0; i < MaxTevRegs; ++i) {
    u.tevRegs[i] = gx.colorRegs[i];
  }
  for (u32 i = 0; i < MaxKColors; ++i) {
    u.kcolors[i] = gx.kcolors[i];
  }
  for (u32 c = 0; c < MaxColorChannels; ++c) {
    const auto& cc = config.colorChannels[c];
    const auto& state = gx.colorChannelState[c];
    u.chanAmb[c] = state.ambColor;
    u.chanMat[c] = state.matColor;
    u.chans[c] = static_cast<u32>(cc.lightingEnabled) | static_cast<u32>(cc.matSrc == GX_SRC_VTX) << 1 |
                 static_cast<u32>(cc.ambSrc == GX_SRC_VTX) << 2 | (static_cast<u32>(cc.diffFn) & 3) << 3 |
                 (static_cast<u32>(cc.attnFn) & 3) << 5 | (static_cast<u32>(state.lightMask.to_ulong()) & 0xFF) << 8;
  }
  u.fog = draw_fog(gx);
  for (u32 i = 0; i < MaxTexCoord; ++i) {
    const auto& scale = gx.texCoordScales[i];
    u.texcoordScale[i] = Vec4{static_cast<f32>(scale.scaleS) + 1.0f, static_cast<f32>(scale.scaleT) + 1.0f, 0.0f, 0.0f};
  }
  for (u32 i = 0; i < MaxIndTexMtxs; ++i) {
    const auto& mtx = gx.indTexMtxs[i];
    u.indMtx[i * 2] = Vec4{mtx.mtx.m0.x, mtx.mtx.m0.y, mtx.mtx.m1.x, mtx.mtx.m1.y};
    u.indMtx[i * 2 + 1] = Vec4{mtx.mtx.m2.x, mtx.mtx.m2.y, std::exp2f(mtx.scaleExp), 0.0f};
  }
  for (u32 i = 0; i < MaxTextures; ++i) {
    if (info.sampledTextures.test(i)) {
      u.texSizeBias[i] = textureValues ? (*textureValues)[i] : texture_size_bias(gx.textures[i], gx); // RL-NX:
    }
  }

  // TEV stages (packing: see uber.cpp)
  std::array<bool, MaxTevRegs> colorNormalized{};
  std::array<bool, MaxTevRegs> alphaNormalized{};
  const u32 stageCount = std::min<u32>(config.tevStageCount, MaxTevStages);
  for (u32 i = 0; i < stageCount; ++i) {
    const auto& st = config.tevStages[i];
    const auto& c = st.colorPass;
    const auto& a = st.alphaPass;
    u32* w = u.stages[i];
    w[0] = static_cast<u32>(c.a) | static_cast<u32>(c.b) << 4 | static_cast<u32>(c.c) << 8 |
           static_cast<u32>(c.d) << 12 | static_cast<u32>(a.a) << 16 | static_cast<u32>(a.b) << 19 |
           static_cast<u32>(a.c) << 22 | static_cast<u32>(a.d) << 25;
    w[1] = uber_tev_op(st.colorOp);
    w[1] |= static_cast<u32>(!uber_color_arg_normalized(c.a, colorNormalized, alphaNormalized)) << 11;
    w[1] |= static_cast<u32>(!uber_color_arg_normalized(c.b, colorNormalized, alphaNormalized)) << 12;
    w[1] |= static_cast<u32>(!uber_color_arg_normalized(c.c, colorNormalized, alphaNormalized)) << 13;
    colorNormalized[st.colorOp.outReg & 3] = st.colorOp.clamp;
    w[1] |= uber_tev_op(st.alphaOp) << 16;
    w[1] |= static_cast<u32>(!uber_alpha_arg_normalized(a.a, alphaNormalized)) << 27;
    w[1] |= static_cast<u32>(!uber_alpha_arg_normalized(a.b, alphaNormalized)) << 28;
    w[1] |= static_cast<u32>(!uber_alpha_arg_normalized(a.c, alphaNormalized)) << 29;
    alphaNormalized[st.alphaOp.outReg & 3] = st.alphaOp.clamp;

    const u32 texMap = st.texMapId == GX_TEXMAP_NULL ? 15u : static_cast<u32>(st.texMapId) & 7;
    const u32 texCoord = st.texCoordId == GX_TEXCOORD_NULL ? 15u : static_cast<u32>(st.texCoordId) & 7;
    u32 ras = 2; // zero
    if (st.channelId == GX_ALPHA_BUMP) {
      ras = 3;
    } else if (st.channelId == GX_ALPHA_BUMPN) {
      ras = 4;
    } else if (st.channelId != GX_COLOR_ZERO && st.channelId != GX_COLOR_NULL) {
      ras = color_channel(st.channelId);
    }
    w[2] = (static_cast<u32>(st.kcSel) & 31) | (static_cast<u32>(st.kaSel) & 31) << 5 | texMap << 10 |
           texCoord << 14 | (static_cast<u32>(st.tevSwapTex) & 3) << 18 | (static_cast<u32>(st.tevSwapRas) & 3) << 20 |
           ras << 22 | static_cast<u32>(uber_stage_samples(st)) << 25;

    const bool hasIndStage = st.indTexStage < config.numIndStages;
    const bool needsIndCoord = st.indTexMtxId != GX_ITM_OFF;
    const bool needsTevTexCoord =
        needsIndCoord || st.indTexWrapS != GX_ITW_OFF || st.indTexWrapT != GX_ITW_OFF || st.indTexAddPrev;
    const bool hasBaseTexture = st.texMapId != GX_TEXMAP_NULL;
    const bool hasBaseCoord = st.texCoordId != GX_TEXCOORD_NULL && hasBaseTexture;
    u32 kind = 0;
    u32 mtx = 0;
    if (needsIndCoord && hasIndStage) {
      if (st.indTexMtxId >= GX_ITM_0 && st.indTexMtxId <= GX_ITM_2) {
        kind = 1;
        mtx = st.indTexMtxId - GX_ITM_0;
      } else if (st.indTexMtxId >= GX_ITM_S0 && st.indTexMtxId <= GX_ITM_S2 && hasBaseCoord) {
        kind = 2;
        mtx = st.indTexMtxId - GX_ITM_S0;
      } else if (st.indTexMtxId >= GX_ITM_T0 && st.indTexMtxId <= GX_ITM_T2 && hasBaseCoord) {
        kind = 3;
        mtx = st.indTexMtxId - GX_ITM_T0;
      }
    }
    const bool simple = st.indTexMtxId == GX_ITM_OFF && !st.indTexAddPrev;
    const bool bump = hasIndStage && st.indTexAlphaSel != GX_ITBA_OFF;
    w[3] = (static_cast<u32>(st.indTexStage) & 3) | (static_cast<u32>(st.indTexFormat) & 3) << 2 |
           (static_cast<u32>(st.indTexBiasSel) & 7) << 4 | kind << 9 | mtx << 11 |
           (static_cast<u32>(st.indTexWrapS) & 7) << 13 | (static_cast<u32>(st.indTexWrapT) & 7) << 16 |
           static_cast<u32>(st.indTexAddPrev) << 19 | static_cast<u32>(needsTevTexCoord) << 20 |
           static_cast<u32>(hasBaseCoord) << 22 | static_cast<u32>(simple) << 23 |
           static_cast<u32>(hasBaseTexture) << 24 | static_cast<u32>(bump) << 25 |
           (bump ? (static_cast<u32>(st.indTexAlphaSel) - 1) & 3 : 0u) << 26;
  }

  // texgens
  for (u32 i = 0; i < MaxTexCoord; ++i) {
    const auto& t = config.tcgs[i];
    u32 kind = 3; // SRTG
    if (t.type == GX_TG_MTX3x4) {
      kind = 0;
    } else if (t.type == GX_TG_MTX2x4) {
      kind = 1;
    } else if (t.type >= GX_TG_BUMP0 && t.type <= GX_TG_BUMP7) {
      kind = 2;
    }
    u32 matrix = 0; // identity
    if (info.indexAttr.test(GX_VA_TEX0MTXIDX + i)) {
      matrix = 2; // per vertex
    } else if (t.mtx != GX_IDENTITY) {
      matrix = 1 | (static_cast<u32>(t.mtx) / 3) << 4;
    }
    const bool post = t.postMtx != GX_PTIDENTITY;
    if (post) {
      u.tcgPost[i] = gx.ptTexMtxs[((t.postMtx - GX_PTTEXMTX0) / 3) % MaxPTTexMtx];
    }
    u.tcgs[i][0] = kind | (kind == 2 ? static_cast<u32>(t.type - GX_TG_BUMP0) << 4 : 0u);
    u.tcgs[i][1] = static_cast<u32>(t.src);
    u.tcgs[i][2] = matrix;
    u.tcgs[i][3] = static_cast<u32>(t.normalize) | static_cast<u32>(post) << 1 | (static_cast<u32>(t.embossSrc) & 7) << 4;
  }

  // vertex format
  for (u32 a = GX_VA_PNMTXIDX; a <= GX_VA_TEX7; ++a) {
    const auto& m = config.attrs[a];
    if (m.attrType == GX_NONE) {
      continue;
    }
    u.attrs[a] = (static_cast<u32>(m.attrType) & 3) | (static_cast<u32>(m.cnt) & 15) << 2 |
                 (static_cast<u32>(m.compType) & 7) << 6 | static_cast<u32>(m.le) << 9 | static_cast<u32>(m.nbt3) << 10 |
                 (static_cast<u32>(m.frac) & 31) << 11 | static_cast<u32>(m.offset) << 16 |
                 static_cast<u32>(m.stride) << 24;
  }

  for (u32 i = 0; i < MaxIndStages; ++i) {
    const auto& s = config.indStages[i];
    u.indStages[i] = (static_cast<u32>(s.texCoordId) & 15) | (static_cast<u32>(s.texMapId) & 15) << 4 |
                     (static_cast<u32>(s.scaleS) & 15) << 8 | (static_cast<u32>(s.scaleT) & 15) << 12 |
                     static_cast<u32>(info.usedIndStages.test(i)) << 16;
  }

  u.counts[0] = stageCount;
  u.counts[1] = gx.numTexGens;
  u.counts[2] = config.numIndStages;
  u.counts[3] = config.vtxStride;
  const auto& ac = config.alphaCompare;
  u.flags[0] = (static_cast<u32>(ac.comp0) & 7) | (static_cast<u32>(ac.op) & 3) << 3 |
               (static_cast<u32>(ac.comp1) & 7) << 5 | (ac.ref0 & 0xFF) << 8 | (ac.ref1 & 0xFF) << 16;
  u.flags[1] = (static_cast<u32>(config.fogType) & 15) | static_cast<u32>(config.fogRangeEnabled) << 4;
  for (u32 e = 0; e < MaxTevSwap; ++e) {
    const auto& sw = config.tevSwapTable[e];
    u.flags[2] |= ((static_cast<u32>(sw.red) & 3) | (static_cast<u32>(sw.green) & 3) << 2 |
                   (static_cast<u32>(sw.blue) & 3) << 4 | (static_cast<u32>(sw.alpha) & 3) << 6)
                  << (e * 8);
  }
  if (stageCount != 0) {
    const auto& last = config.tevStages[stageCount - 1];
    const u32 lastColor = static_cast<u32>(last.colorOp.outReg) & 3;
    const u32 lastAlpha = static_cast<u32>(last.alphaOp.outReg) & 3;
    u.flags[3] = static_cast<u32>(!colorNormalized[lastColor]) << 1 | static_cast<u32>(!alphaNormalized[lastAlpha]) << 2 |
                 lastColor << 3 | lastAlpha << 5;
  }
  u.flags[3] |= static_cast<u32>(info.usedIndStages.any());
  u.flags[3] |= static_cast<u32>(config.attrs[GX_VA_NRM].attrType != GX_NONE) << 7;
  u.nbtCache[0] = gx.nbtCache[0];
  u.nbtCache[1] = gx.nbtCache[1];

}
// RL-NX: Compatibility reuses its owner scratch; native jobs have independent stack output.
gfx::Range build_uber_uniform(const ShaderConfig& config, const ShaderInfo& info) noexcept {
  ZoneScoped;
  static UberUniform u;
  fill_uber_uniform<true>(u, config, info, g_gxState);
  return gfx::push_uniform(reinterpret_cast<const u8*>(&u), sizeof(u));
}
// RL-NX: Run on the resource owner while texture versions are stable, before publication.
std::array<Vec4<f32>, MaxTextures> capture_scene_texture_constants(const GXState& state, const ShaderInfo& info) noexcept {
  std::array<Vec4<f32>, MaxTextures> values{};
  for (size_t i=0;i<values.size();++i) if (info.sampledTextures.test(i)) values[i]=texture_size_bias(state.textures[i],state);
  return values;
}
// RL-NX (Stage79): Separate binding slices, preserving the existing shader-visible values.
void write_scene_constants(const scene::ConstantLayout& layout, std::array<scene::ConstantSpan, scene::ConstantBlockCount> spans, const GXState& state, const ShaderConfig& config, const ShaderInfo& info, const std::array<Vec4<f32>, MaxTextures>& textureValues, bool uber) noexcept {
  scene::ConstantWriter writer(layout, spans);
  if (uber) {
    UberUniform values;
    fill_uber_uniform<false>(values, config, info, state, &textureValues);
    writer.append(values);
  } else {
    fill_uniform_state<false>(writer, info, state, &textureValues);
  }
  writer.finish();
}
void write_uber_uniform(gfx::UniformWriter& writer, const GXState& state, const ShaderConfig& config, const ShaderInfo& info) noexcept {
  UberUniform u;
  fill_uber_uniform<false>(u, config, info, state);
  writer.append(&u, sizeof(u));
}


// RL-NX (Stage81): Canonical ingress for comparison/control; workers never receive GXState or TextureRef.
scene::ComponentCapture scene::capture_scene_components(const GXState& gx,const ShaderConfig& config,u32 targetWidth) {
  ComponentCapture out;
  out.view.raster=gx.renderViewport;out.view.scissor=gx.renderScissor;
  out.view.renderSize={gx.renderViewport.width,gx.renderViewport.height};out.view.logicalSize={gx.logicalViewport.width,gx.logicalViewport.height};
  out.view.projection=draw_projection(gx);out.view.depthRange=draw_depth_range(gx);out.view.fog=draw_fog(gx);
  if(config.fogRangeEnabled){
    out.view.fogRange.resize(targetWidth);const auto& fog=out.view.fog;
    for(u32 x=0;x<targetWidth;++x){const f32 screenX=((f32(x)+.5f)/std::max(gx.renderViewport.width,1.f))*2.f-1.f;
      const f32 offset=screenX-fog.rangeCenter,rangeIndex=std::clamp(9.f-std::abs(offset)*9.f,0.f,9.f);
      const u32 lower=u32(rangeIndex),upper=std::min(lower+1,9u);const f32 fraction=rangeIndex-f32(lower);
      const f32 k=std::max(fog.rangeK[lower/4][lower%4]*(1.f-fraction)+fog.rangeK[upper/4][upper%4]*fraction,.000001f);
      out.view.fogRange[x]=std::sqrt(offset*offset+k*k)/k;
    }
  }
  out.material.kcolors=gx.kcolors;out.material.numTexGens=gx.numTexGens;
  out.material.textureViewSizes={gx.renderViewport.width,gx.renderViewport.height,gx.logicalViewport.width,gx.logicalViewport.height}; // RL-NX: Capture bias dependency.
  for(u32 i=0;i<8;++i){const auto& scale=gx.texCoordScales[i];out.material.scales[i]={f32(scale.scaleS)+1.f,f32(scale.scaleT)+1.f,0,0};out.material.textures[i]=texture_size_bias(gx.textures[i],gx);}
  for(u32 i=0;i<3;++i){const auto& m=gx.indTexMtxs[i];out.material.indirect[i*2]={m.mtx.m0.x,m.mtx.m0.y,m.mtx.m1.x,m.mtx.m1.y};out.material.indirect[i*2+1]={m.mtx.m2.x,m.mtx.m2.y,std::exp2f(m.scaleExp),0};}
  for(u32 i=0;i<MaxPnMtx;++i){out.instance.positions[i]=gx.pnMtx[i].pos;out.instance.normals[i]=gx.pnMtx[i].nrm;}
  out.instance.textures=gx.texMtxs;out.instance.postTextures=gx.ptTexMtxs;out.instance.tev=gx.colorRegs;
  for(u32 i=0;i<4;++i){out.instance.ambient[i]=gx.colorChannelState[i].ambColor;out.instance.material[i]=gx.colorChannelState[i].matColor;out.lights.masks[i]=u32(gx.colorChannelState[i].lightMask.to_ulong());}
  out.lights.lights=gx.lights;out.draw.plane=gx.zFreezePlane;out.draw.nbt=gx.nbtCache;
  if(config.lineMode==3){out.draw.line={f32(gx.pointSize)/6.f,1.f,tex_offset(gx.pointTexOffset)};out.draw.lineMask=point_texcoord_mask(gx);}
  else if(config.lineMode){out.draw.line={f32(gx.lineWidth)/6.f,gx.lineHalfAspect?.5f:1.f,tex_offset(gx.lineTexOffset)};out.draw.lineMask=line_texcoord_mask(gx);}
  return out;
}

} // namespace aurora::gx
// RL-NX (Stage148): perfmon_switch.cpp reads the matrix pool totals.
extern "C" void rlnxMatrixPoolTotals(uint64_t* out) { aurora::gx::matrix_pool_totals(out); }
