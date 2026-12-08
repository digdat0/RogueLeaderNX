// RL-NX (Stage87): Owned, pointer-free semantic types for native scene passes and Hoth material lowering.
// No Ctx, guest stack pointers, unpinned VM spans, or mutable global GXState references.
#pragma once
#include <array>
#include <cstdint>
#include <vector>

namespace rt::native_scene {

struct Float2x4 {
  std::array<float, 8> m{};
  bool operator==(const Float2x4&) const = default;
};

struct Float3x4 {
  std::array<float, 12> m{};
  bool operator==(const Float3x4&) const = default;
};

struct Rgba8 {
  uint8_t r = 0, g = 0, b = 0, a = 0;
  bool operator==(const Rgba8&) const = default;
};

struct NativeLightRecord {
  Rgba8 color{};
  std::array<float, 3> cosAtt{1.f, 0.f, 0.f};
  std::array<float, 3> distAtt{1.f, 0.f, 0.f};
  std::array<float, 3> pos{0.f, 0.f, 0.f};
  std::array<float, 3> dir{0.f, 0.f, 0.f};
  bool operator==(const NativeLightRecord&) const = default;
};

// RL-NX (Stage87): Exact Stage85/86 owned input for Hoth begin/setup/bucket/end lowering.
struct HothPhaseInput {
  // Policy & render-context flags
  bool gameDitherEnabled = true;
  bool renderContextDirty = false;   // byte R+1DC
  uint8_t ditherStrengthGuest = 0;   // byte R+1D4 (never zeroed in guest memory by gameDither=false)
  uint32_t extraColorFlagWord = 0;   // u32[0x7FE1C4A0 + 0x654] (bit 0x8000)
  Rgba8 contextColor5D{};            // unaligned u32 at C+5D
  Rgba8 renderStateColor74{};        // bytes at [80096180]+74..76
  Rgba8 renderStateColor78{};        // bytes at [80096180]+78..7A

  // Lighting & channel inputs
  uint32_t lightMaskA8 = 0;          // u32[800961A8]
  uint32_t lightMaskAC = 0;          // u32[800961AC]
  uint32_t specialLightIndex = 0xFFFFFFFFu; // u32[800961B0]
  uint8_t global6191 = 0;            // u8[80096191]
  uint32_t global619C = 0;           // u32[8009619C]
  Rgba8 ambient4{};                  // u32[800953E8] (r13 - 0x59B8)
  Rgba8 ambient5{};                  // u32[[800961A0] + 8]
  Rgba8 material45{};                // u32[800953EC] (r13 - 0x59B4)
  std::array<NativeLightRecord, 8> lights{};
  bool optionalSlot7LightActive = false; // byte R+190 != 0 && byte 80096191 != 0
  std::array<float, 3> slot7LightPos{};  // 3 floats at 7FE05E60

  // Optional terrain texture groups (S+10B, S+12C, S+150)
  uint8_t opt10B = 0;
  uint8_t opt12C = 0;
  uint8_t opt150 = 0;
  float scale10B = 0.f;              // f32[80095FB8]
  float scale12C = 0.f;              // f32[80095FC0]
  float globalScaleAD74 = 1.f;       // f32[8009AD74] (r2 - 0x3CAC)
  float globalZeroAD70 = 0.f;        // f32[8009AD70] (r2 - 0x3CB0)
  float animScale8FE8 = 0.f;         // f32[80093D88] (r13 - 0x7018)
  float animScale8FEC = 0.f;         // f32[80093D8C] (r13 - 0x7014)
  float animRate8FF0 = 0.f;          // f32[80093D90] (r13 - 0x7010)
  float animRate8FF4 = 0.f;          // f32[80093D94] (r13 - 0x700C)
  float animDeltaMul = 0.f;          // f32[7FDE8288]
  float animOffsetOldX = 0.f;        // OLD f32[800961D8] captured BEFORE advance
  float animOffsetOldY = 0.f;        // OLD f32[800961DC] captured BEFORE advance

  // Render-state [80096180] fields for 7FD303AC / 7FD2D34C
  int32_t renderStateMode = 0;       // s32[[80096180] + 0]
  uint8_t renderStateByte4 = 0;      // u8[[80096180] + 4]
  uint8_t renderStateByte6 = 0;      // u8[[80096180] + 6]
  float renderStateFloatAC = 0.f;    // f32[[80096180] + AC]

  // Begin matrix table S+EC (up to 16 2x4 matrices) and S+84 special selector
  uint16_t baseMatrixCount = 0;      // u16(arg3 + 0x47C)
  std::vector<Float2x4> baseMatrices;
  uint32_t specialSelector84 = 0xFFFFFFFFu; // u32[S + 0x84]
  std::array<uint8_t, 16> texIndexTableC8{}; // bytes S+C8..D7

  // Exit cull restore
  uint32_t savedCullMode = 0xFFFFFFFFu; // u32[C + 0x40]
};

// RL-NX (Stage87): Per-bucket input matching 7FCC54E0 / 7FCC5688.
struct HothBucketInput {
  uint32_t bucketFlags = 0;          // low 2 bits = mode (0..3), nibbles 4..7, 8..11, 12..15
  uint32_t flagR6 = 0;               // incoming r6 to 7FCC5688
  uint32_t flagR7 = 0;               // incoming r7 to 7FCC5688
  uint32_t flagR8 = 0;               // incoming r8 to 7FCC5688
  bool hasStage0Tile = false;        // arg5 != 0
  uint16_t stage0TexIndex = 0;       // resolved only on cache miss when mode >= 2 && hasStage0Tile
  uint16_t extraTexGenSelector = 0;  // u16(arg3 + 0x47C) used for texgen2 (mode2) / texgen3 (mode3)
};

// Explicit TEV stage representation (mirrors GX SDK calls in exact order).
struct HothTevStageDesc {
  uint8_t texCoord = 0xFF;
  uint8_t texMap = 0xFF;
  uint8_t channel = 0xFF;
  std::array<uint8_t, 4> colorIn{15, 15, 15, 15};
  std::array<uint8_t, 4> alphaIn{7, 7, 7, 7};
  uint8_t colorOp = 0, colorBias = 0, colorScale = 0, colorClamp = 1, colorOutReg = 0;
  uint8_t alphaOp = 0, alphaBias = 0, alphaScale = 0, alphaClamp = 1, alphaOutReg = 0;
  uint8_t rasSwap = 0, texSwap = 0;
  uint8_t kColorSel = 0, kAlphaSel = 0;
  bool operator==(const HothTevStageDesc&) const = default;
};

struct HothTexGenDesc {
  uint8_t type = 1;       // GX_TG_MTX2x4 = 1, GX_TG_MTX3x4 = 0
  uint8_t src = 0;        // GX_TG_POS = 0, etc.
  uint32_t rawMtx = 60;   // raw XF selector (e.g. 3, 5, 7, 9, 11, ..., 60=GX_IDENTITY)
  uint8_t normalize = 0;
  uint8_t postMtx = 0x7D; // GX_PTIDENTITY = 125
  bool operator==(const HothTexGenDesc&) const = default;
};

struct HothChanCtrlDesc {
  bool enable = false;
  uint8_t ambSrc = 0;
  uint8_t matSrc = 0;
  uint32_t lightMask = 0;
  uint8_t diffFn = 0;
  uint8_t attnFn = 2; // GX_AF_NONE = 2
  bool operator==(const HothChanCtrlDesc&) const = default;
};

// RL-NX (Stage87): Explicit Hoth semantic state + guest cache history.
// Clearly separates canonical GPU semantic state from guest cache bytes/words.
struct HothSemanticState {
  // Phase & animation state
  uint32_t texturePhase = 0;         // 0 = normal LRU, 1 = Hoth direct
  float animOffsetNewX = 0.f;
  float animOffsetNewY = 0.f;
  bool animOffsetsAdvanced = false;
  bool slot7LightFlagCleared = false;

  // Guest cache history (exact signed/unsigned widths from Stage82/83/85)
  std::array<uint8_t, 3> cacheTexF0{0xFF, 0xFF, 0xFF};
  std::array<uint32_t, 4> cacheTexGenF4{0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu};
  std::array<uint8_t, 5> cacheMode104{0xFF, 0xFF, 0xFF, 0xFF, 0xFF};
  uint8_t alphaMode10A = 0;
  uint8_t deferredGlobal620D = 0;
  uint8_t prevTevStageCount = 16;    // C+4E
  std::array<uint8_t, 16> histSwap{};    // H + 0x00
  std::array<uint8_t, 16> histKAlpha{};  // H + 0x10
  std::array<uint8_t, 16> histColorOp{}; // H + 0x20
  std::array<uint8_t, 16> histAlphaOp{}; // H + 0x30

  // Canonical GPU semantic state
  uint8_t numChans = 0;
  std::array<HothChanCtrlDesc, 4> chanCtrl{};
  std::array<Rgba8, 2> chanAmb{};    // COLOR0A0, COLOR1A1
  std::array<Rgba8, 2> chanMat{};
  std::array<Rgba8, 4> tevColors{};  // TEVPREV, TEVREG0..2

  bool depthCompare = true;
  uint8_t depthFunc = 3;             // GX_LEQUAL
  bool depthUpdate = true;
  uint8_t blendMode = 0;             // GX_BM_NONE
  uint8_t blendSrc = 0;
  uint8_t blendDst = 0;
  uint8_t blendOp = 5;
  uint8_t cullMode = 1;              // GX_CULL_FRONT/BACK

  uint8_t alphaComp0 = 7, alphaRef0 = 0, alphaOp = 0, alphaComp1 = 7, alphaRef1 = 0;
  bool zCompLocBeforeTex = true;

  uint8_t numTevStages = 1;
  uint8_t numTexGens = 0;
  std::array<HothTevStageDesc, 16> tevStages{};
  std::array<HothTexGenDesc, 8> texGens{};

  // Bound texture object indices per stage (0xFFFF = unchanged/unbound)
  std::array<uint16_t, 8> boundTexStage{0xFFFF, 0xFFFF, 0xFFFF, 0xFFFF, 0xFFFF, 0xFFFF, 0xFFFF, 0xFFFF};
  bool stage0LoadedOnMiss = false;

  // Owned 2x4 texture matrices keyed by raw XF selector (3, 5, 7, 9, 11, ...)
  struct RawTexMtxEntry {
    uint32_t rawSelector = 0;
    Float2x4 matrix{};
  };
  std::vector<RawTexMtxEntry> loadedTexMatrices;

  // Lights
  std::array<NativeLightRecord, 8> lights{};

  // Effective dither alpha actually applied after gameDither policy
  uint8_t effectiveDitherAlpha = 0;
};

} // namespace rt::native_scene
