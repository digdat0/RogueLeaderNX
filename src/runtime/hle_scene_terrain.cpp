// RL-NX (Stage87/89): Core 1 owner-side Hoth terrain adapter and Option-A dirty-context handoff.
// Preserves 16,384 visible-tile-list protection and rejects unsupported ranges BEFORE any
// irreversible guest writes so the original runs at most once.
#include "funcs.h"
#include "runtime.h"
#include "settings.h"
#include "native_span.h"
#include "gfx/native_scene/hoth_material.hpp"
#include "gfx/native_scene/hoth_geometry.hpp"
#include "../../extern/aurora/lib/gx/native_translator.hpp"
#include <atomic>
#include <cstdlib>
#include <cstring>

extern "C" int rlnxNativeSceneActive();

namespace rt {
namespace {
std::atomic<uint64_t> sHothPreflightChecked{0};
std::atomic<uint64_t> sHothPreflightRejected{0};
std::atomic<uint64_t> sHothNativePasses{0};

constexpr u32 kHothState = 0x7FDF5E60u;
constexpr u32 kSdaBase = 0x8009ADA0u;
constexpr u32 kSda2Base = 0x8009EA20u;
inline u16 readBe16(const u8* p) noexcept { return u16((u16(p[0]) << 8) | u16(p[1])); }

bool hothExperimentalEnabled() noexcept {
  static const bool on = []() {
    const char* e = std::getenv("R2_NATIVE_SCENE_HOTH");
    return e != nullptr && *e != '\0' && *e != '0';
  }();
  return on;
}

// RL-NX (Stage87/89): Option-A native->legacy boundary handoff.
// Setting R+1DC = 1 causes the next legacy draw's 7FD34A78 check to run the game's own
// 7FD34BA8 -> 7FD2A270 -> 7FD34C3C(1) reset, eliminating per-byte SDK shadow mirroring.
void markRenderContextDirty() noexcept {
  const u8* rPtrSpan = nativeSpan(kSdaBase + 0xFFFFB460u, 4, false);
  if (!rPtrSpan) return;
  const u32 rAddr = ld32be(rPtrSpan);
  if (!rAddr) return;
  if (u8* dirtyByte = nativeSpan(rAddr + 0x1DCu, 1, true)) {
    *dirtyByte = 1u;
  }
}

bool captureHothPhaseInput(native_scene::HothPhaseInput& out) noexcept {
  out = native_scene::HothPhaseInput{};
  const u8* sSpan = nativeSpan(kHothState, 0x174u, false);
  if (!sSpan) return false;

  const u8* rPtrSpan = nativeSpan(kSdaBase + 0xFFFFB460u, 4, false);
  const u8* cPtrSpan = nativeSpan(kSdaBase + 0xFFFFB468u, 4, false);
  const u8* rsPtrSpan = nativeSpan(kSdaBase + 0xFFFFB3E0u, 4, false);
  if (!rPtrSpan || !cPtrSpan || !rsPtrSpan) return false;

  const u32 rAddr = ld32be(rPtrSpan);
  const u32 cAddr = ld32be(cPtrSpan);
  const u32 rsAddr = ld32be(rsPtrSpan);
  const u8* rSpan = nativeSpan(rAddr, 0x1E0u, false);
  const u8* cSpan = nativeSpan(cAddr, 0x70u, false);
  const u8* rsSpan = nativeSpan(rsAddr, 0xB0u, false);
  if (!rSpan || !cSpan || !rsSpan) return false;

  out.gameDitherEnabled = settings::get().gameDither;
  out.renderContextDirty = rSpan[0x1DCu] != 0;
  out.ditherStrengthGuest = rSpan[0x1D4u];

  const u32 c5d = ld32be(cSpan + 0x5Du);
  out.contextColor5D = {u8(c5d >> 24), u8(c5d >> 16), u8(c5d >> 8), u8(c5d)};
  out.renderStateColor74 = {rsSpan[0x74u], rsSpan[0x75u], rsSpan[0x76u], 0xFFu};
  out.renderStateColor78 = {rsSpan[0x78u], rsSpan[0x79u], rsSpan[0x7Au], out.ditherStrengthGuest};
  out.renderStateMode = s32(ld32be(rsSpan + 0x00u));
  out.renderStateByte4 = rsSpan[0x04u];
  out.renderStateByte6 = rsSpan[0x06u];
  out.renderStateFloatAC = bflt(ld32be(rsSpan + 0xACu));

  out.opt10B = sSpan[0x10Bu];
  out.opt12C = sSpan[0x12Cu];
  out.opt150 = sSpan[0x150u];
  out.specialSelector84 = ld32be(sSpan + 0x84u);
  std::memcpy(out.texIndexTableC8.data(), sSpan + 0xC8u, 16);
  out.savedCullMode = ld32be(cSpan + 0x40u);

  const u8* a8Span = nativeSpan(kSdaBase + 0xFFFFB408u, 8, false);
  const u8* animOldSpan = nativeSpan(kSdaBase + 0xFFFFB438u, 8, false);
  const u8* zeroSpan = nativeSpan(kSda2Base + 0xFFFFC350u, 8, false);
  if (!a8Span || !animOldSpan || !zeroSpan) return false;

  out.lightMaskA8 = ld32be(a8Span + 0);
  out.lightMaskAC = ld32be(a8Span + 4);
  out.animOffsetOldX = bflt(ld32be(animOldSpan + 0));
  out.animOffsetOldY = bflt(ld32be(animOldSpan + 4));
  out.globalZeroAD70 = bflt(ld32be(zeroSpan + 0));
  out.globalScaleAD74 = bflt(ld32be(zeroSpan + 4));
  return true;
}

} // namespace

// RL-NX (Stage87/89): Entry point called from hle_HeightTerrainTiles before f_7FCC0A00_orig.
// Returns true ONLY if the whole Hoth pass was admitted and executed natively.
bool tryNativeHothTerrainPass(Ctx& c) noexcept {
  if (!rlnxNativeSceneActive() || !hothExperimentalEnabled()) return false;
  if (g_trace || RT_WATCHING() || (g_irqPending && !g_oracleIo)) return false;

  sHothPreflightChecked.fetch_add(1, std::memory_order_relaxed);

  native_scene::HothPhaseInput phaseInput{};
  if (!captureHothPhaseInput(phaseInput)) {
    sHothPreflightRejected.fetch_add(1, std::memory_order_relaxed);
    return false;
  }

  // Verify bucket array residency before any guest writes.
  const u8* sSpan = nativeSpan(kHothState, 0x174u, false);
  if (!sSpan) {
    sHothPreflightRejected.fetch_add(1, std::memory_order_relaxed);
    return false;
  }
  const u32 bucketsAddr = ld32be(sSpan + 0xBCu);
  const u32 tileListAddr = ld32be(sSpan + 0xC0u);
  if (!bucketsAddr || !tileListAddr) {
    sHothPreflightRejected.fetch_add(1, std::memory_order_relaxed);
    return false;
  }
  const u8* bucketsSpan = nativeSpan(bucketsAddr, 0x900u, false);
  if (!bucketsSpan) {
    sHothPreflightRejected.fetch_add(1, std::memory_order_relaxed);
    return false;
  }

  // Lower Hoth begin/setup state and walk buckets in original order.
  native_scene::HothSemanticState semState{};
  native_scene::lower_hoth_begin_and_setup(semState, phaseInput);

  std::vector<aurora::gx::native::NativeHothBucketSubmit> submits;
  submits.reserve(32);

  for (u32 b = 0; b < 384u; ++b) {
    const u16 head = readBe16(bucketsSpan + b * 6u + 0u);
    if (head == 0u) continue;
    native_scene::HothBucketInput bin{};
    bin.bucketFlags = (b & 3u) | ((b & 0x3Cu) << 2);
    if (!native_scene::lower_hoth_bucket(semState, phaseInput, bin)) continue;

    aurora::gx::native::NativeHothBucketSubmit sub{};
    sub.cullMode = semState.cullMode;
    sub.zCompLocBeforeTex = semState.zCompLocBeforeTex;
    sub.depthCompare = semState.depthCompare;
    sub.depthUpdate = semState.depthUpdate;
    sub.blendMode = semState.blendMode;
    sub.blendSrc = semState.blendSrc;
    sub.blendDst = semState.blendDst;
    sub.blendOp = semState.blendOp;
    sub.numChans = semState.numChans;
    sub.numTevStages = semState.numTevStages;
    sub.numTexGens = semState.numTexGens;
    for (u32 k = 0; k < 4u; ++k) {
      sub.kcolors[k][0] = semState.tevColors[k].r / 255.f;
      sub.kcolors[k][1] = semState.tevColors[k].g / 255.f;
      sub.kcolors[k][2] = semState.tevColors[k].b / 255.f;
      sub.kcolors[k][3] = semState.tevColors[k].a / 255.f;
    }
    native_scene::HothRemappedMatrices remapped{};
    if (native_scene::remap_hoth_tex_matrices(semState, remapped)) {
      sub.texMtxCount = static_cast<uint8_t>(remapped.count);
      for (u32 m = 0; m < remapped.count && m < 10u; ++m) {
        std::memcpy(sub.texMtx2x4[m], remapped.slots[m].m.data(), sizeof(sub.texMtx2x4[m]));
      }
      for (u32 g = 0; g < semState.numTexGens && g < 8u; ++g) {
        sub.texGens[g].type = semState.texGens[g].type;
        sub.texGens[g].src = semState.texGens[g].src;
        sub.texGens[g].normalize = semState.texGens[g].normalize;
        sub.texGens[g].postMtx = semState.texGens[g].postMtx;
        sub.texGens[g].mappedMtx = remapped.texGenMappedMtx[g];
      }
    }
    for (u32 t = 0; t < semState.numTevStages && t < 16u; ++t) {
      const auto& src = semState.tevStages[t];
      auto& dst = sub.tevStages[t];
      dst.texCoord = src.texCoord; dst.texMap = src.texMap; dst.channel = src.channel;
      for (u32 j = 0; j < 4u; ++j) { dst.colorIn[j] = src.colorIn[j]; dst.alphaIn[j] = src.alphaIn[j]; }
      dst.colorOp = src.colorOp; dst.colorBias = src.colorBias; dst.colorScale = src.colorScale;
      dst.colorClamp = src.colorClamp; dst.colorOutReg = src.colorOutReg;
      dst.alphaOp = src.alphaOp; dst.alphaBias = src.alphaBias; dst.alphaScale = src.alphaScale;
      dst.alphaClamp = src.alphaClamp; dst.alphaOutReg = src.alphaOutReg;
      dst.rasSwap = src.rasSwap; dst.texSwap = src.texSwap;
      dst.kColorSel = src.kColorSel; dst.kAlphaSel = src.kAlphaSel;
    }
    u16 recIdx = head;
    u32 guard = 0;
    while (recIdx != 0u && guard < 16384u) {
      const u8* rec = nativeSpan(tileListAddr + u32(recIdx) * 12u, 12u, false);
      if (!rec) {
        sHothPreflightRejected.fetch_add(1, std::memory_order_relaxed);
        return false;
      }
      const u8 lod = rec[10] & 3u;
      const u16 startIdx = readBe16(rec + 4u);
      const u16 rowStride = 9u;
      if (!native_scene::append_hoth_tile_geometry(lod, startIdx, rowStride, sub.vertices, sub.indices)) {
        break;
      }
      recIdx = readBe16(rec + 0u);
      ++guard;
    }
    if (!sub.indices.empty()) {
      sub.vertexCount = static_cast<u32>(sub.vertices.size() / 8u);
      sub.indexCount = static_cast<u32>(sub.indices.size());
      submits.push_back(std::move(sub));
    }
  }

  if (submits.empty()) {
    sHothPreflightRejected.fetch_add(1, std::memory_order_relaxed);
    return false;
  }

  // Commit persistent animation offsets if S+150 was active, restore phase 0, and mark R+1DC=1.
  if (semState.animOffsetsAdvanced) {
    if (u8* animSpan = nativeSpan(kSdaBase + 0xFFFFB438u, 8, true)) {
      st32be(animSpan + 0, fbits(semState.animOffsetNewX));
      st32be(animSpan + 4, fbits(semState.animOffsetNewY));
    }
  }
  native_scene::lower_hoth_end(semState, phaseInput.savedCullMode);
  aurora::gx::native::submit_hoth_pass(std::move(submits));
  markRenderContextDirty();
  (void)c;
  sHothNativePasses.fetch_add(1, std::memory_order_relaxed);
  return true;
}

extern "C" void rlnxNativeHothTotals(uint64_t* out) {
  out[0] = sHothPreflightChecked.load(std::memory_order_relaxed);
  out[1] = sHothPreflightRejected.load(std::memory_order_relaxed);
  out[2] = sHothNativePasses.load(std::memory_order_relaxed);
}

} // namespace rt
