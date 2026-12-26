// RL-NX (Stage136): optional hardware experiments.
#ifdef __SWITCH__
#ifdef RL_NX_ARRAY_CENSUS // RL-NX (Stage172)
#include <map>
#include <unordered_map>
#endif
#include "tile_packet.hpp" // RL-NX (Stage173)
#include "piece_batch.hpp" // RL-NX (Stage186)
#include "stage136.h"
#include "stage145.h"
#endif
#include "command_processor.hpp"
#include "compiled_mesh.hpp" // RL-NX: Stage75 persistent compiled geometry.
#include "fifo.hpp" // RL-NX: Stage71 direct draw-done callback.
#include "native_translator.hpp" // RL-NX: Stage71 one translator, direct semantic entry points.
#include "native_scene_runtime.hpp" // RL-NX (Stage87): Live Core 0 scene runtime.
#include "prepared_state.hpp" // RL-NX: Stage69 explicit immutable-plan dependency.
#include "decoded_stream.hpp" // RL-NX: Stage 67 direct state/draw dispatch.
#include "index_patterns.hpp" // RL-NX: Stage 29.

#include "../gfx/pipeline_cache.hpp"
#include "../gfx/recording.hpp"
#include "../gfx/resources.hpp"
#include "../internal.hpp"
#include "dolphin/gd/GDGeometry.h"
#include "dolphin/gx/GXAurora.h"
#include "gx.hpp"
#include "pipeline.hpp"
#include "native_material.hpp" // RL-NX (Stage78): Shared explicit-state material compiler.
#include "readback.hpp"
#include "regs.hpp"
#include "shader_info.hpp"
#include "texture.hpp"
#include "uber.hpp"

#include <tracy/Tracy.hpp>

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#if defined(__aarch64__) || defined(RL_NX_PC_NEON)
#include <arm_neon.h>
#endif
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <span>
#include <vector>

// RL-NX: Independently switchable cached index preparation, one writer on the FIFO thread.
namespace {
std::atomic<bool> s_indexPatterns{false};
std::atomic<uint64_t> s_indexCalls{0},s_indexBytes{0},s_indexRebased{0},s_indexFallbacks{0};
}
#include "shadow_cut.hpp" // RL-NX (Stage189)
extern "C" void rlnxTerrainWait(const void* data, size_t size); // RL-NX (Stage173): src/runtime/hle_terrain_build.cpp
extern "C" void rlnxIndexPatternsSet(int on){s_indexPatterns.store(on!=0,std::memory_order_relaxed);}
extern "C" int rlnxIndexPatternsOn(){return s_indexPatterns.load(std::memory_order_relaxed);}
extern "C" void rlnxIndexPatternsTotals(uint64_t* calls,uint64_t* bytes,uint64_t* rebased,uint64_t* fallbacks){
 *calls=s_indexCalls.load(std::memory_order_relaxed);*bytes=s_indexBytes.load(std::memory_order_relaxed);
 *rebased=s_indexRebased.load(std::memory_order_relaxed);*fallbacks=s_indexFallbacks.load(std::memory_order_relaxed);
}
// RL-NX: Stage 67 FIFO-owned totals; snapshots every 256 records avoid per-command atomics.
namespace {std::atomic<uint64_t> s_decodedPublished[6]{};}
extern "C" void rlnxGxDecodedTotals(uint64_t* out) {
  for(unsigned i=0;i<6;++i)out[i]=s_decodedPublished[i].load(std::memory_order_relaxed);
}
#if defined(RL_NX_PCTEST)
namespace rt { extern bool g_pcSide; } // RL-NX (Stage173): PC test program
#endif
namespace aurora::gx::fifo {
namespace {
constexpr Module Log{"aurora::gx::fifo"};

// RL-NX (Stage106): Exact index count + direct u16* writer into GPU staging index buffer (zero intermediate ByteBuffer copy).
u32 calc_idx_count(GXPrimitive prim, u16 vtxCount) noexcept {
  if ((prim == GX_TRIANGLESTRIP || prim == GX_TRIANGLEFAN) && vtxCount < 3) {
    return 0;
  }
  if (prim == GX_QUADS) {
    const bool quadTail = (vtxCount & 3u) == 3;
    const u32 whole = vtxCount & ~3u;
    return (whole / 4) * 6 + (quadTail ? 3u : 0u);
  }
  if (prim == GX_TRIANGLES) {
    return vtxCount - (vtxCount % 3);
  }
  if (prim == GX_TRIANGLEFAN || prim == GX_TRIANGLESTRIP) {
    return (u32(vtxCount) - 2u) * 3u;
  }
  if (prim == GX_LINES || prim == GX_LINESTRIP || prim == GX_POINTS) {
    return 6u;
  }
  UNLIKELY FATAL("unsupported primitive type {}", static_cast<u32>(prim));
}

u32 write_idx_direct(u16* dst, GXPrimitive prim, u16 vtxStart, u16 vtxCount) noexcept {
  if ((prim == GX_TRIANGLESTRIP || prim == GX_TRIANGLEFAN) && vtxCount < 3) {
    return 0;
  }
  if (prim == GX_TRIANGLESTRIP) {
    dst[0] = vtxStart;
    dst[1] = static_cast<u16>(vtxStart + 1);
    dst[2] = static_cast<u16>(vtxStart + 2);
    dst += 3;
    u16 v = 3;
#if defined(__aarch64__) || defined(RL_NX_PC_NEON)
    // RL-NX (Stage131): NEON 12-index/iter (24B) stores into mapped GPU staging memory.
    static constexpr u16 kStripLo[8] = {u16(-1), u16(-2), 0, u16(-1), 0, 1, 1, 0};
    static constexpr u16 kStripHi[4] = {2, 1, 2, 3};
    const uint16x8_t offLo = vld1q_u16(kStripLo);
    const uint16x4_t offHi = vld1_u16(kStripHi);
    while (v + 3 < vtxCount) {
      const u16 idx = static_cast<u16>(vtxStart + v);
      vst1q_u16(dst, vaddq_u16(vdupq_n_u16(idx), offLo));
      vst1_u16(dst + 8, vadd_u16(vdup_n_u16(idx), offHi));
      dst += 12;
      v += 4;
    }
#endif
    while (v + 1 < vtxCount) {
      const u16 idx = static_cast<u16>(vtxStart + v);
      dst[0] = static_cast<u16>(idx - 1);
      dst[1] = static_cast<u16>(idx - 2);
      dst[2] = idx;
      dst[3] = static_cast<u16>(idx - 1);
      dst[4] = idx;
      dst[5] = static_cast<u16>(idx + 1);
      dst += 6;
      v += 2;
    }
    if (v < vtxCount) {
      const u16 idx = static_cast<u16>(vtxStart + v);
      dst[0] = static_cast<u16>(idx - 1);
      dst[1] = static_cast<u16>(idx - 2);
      dst[2] = idx;
    }
    return (u32(vtxCount) - 2u) * 3u;
  }
  if (prim == GX_QUADS) {
    const bool quadTail = (vtxCount & 3u) == 3;
    const u16 whole = vtxCount & ~3u;
    u16 v = 0;
#if defined(__aarch64__) || defined(RL_NX_PC_NEON)
    static constexpr u16 kQuadLo[8] = {0, 1, 2, 2, 3, 0, 4, 5};
    static constexpr u16 kQuadHi[4] = {6, 6, 7, 4};
    const uint16x8_t offLo = vld1q_u16(kQuadLo);
    const uint16x4_t offHi = vld1_u16(kQuadHi);
    for (; v + 8 <= whole; v += 8) {
      const u16 i0 = static_cast<u16>(vtxStart + v);
      vst1q_u16(dst, vaddq_u16(vdupq_n_u16(i0), offLo));
      vst1_u16(dst + 8, vadd_u16(vdup_n_u16(i0), offHi));
      dst += 12;
    }
#endif
    for (; v < whole; v += 4) {
      const u16 i0 = static_cast<u16>(vtxStart + v);
      dst[0] = i0;
      dst[1] = static_cast<u16>(i0 + 1);
      dst[2] = static_cast<u16>(i0 + 2);
      dst[3] = static_cast<u16>(i0 + 2);
      dst[4] = static_cast<u16>(i0 + 3);
      dst[5] = i0;
      dst += 6;
    }
    if (quadTail) {
      const u16 i0 = static_cast<u16>(vtxStart + whole);
      dst[0] = i0;
      dst[1] = static_cast<u16>(i0 + 1);
      dst[2] = static_cast<u16>(i0 + 2);
    }
    return (u32(whole) / 4u) * 6u + (quadTail ? 3u : 0u);
  }
  if (prim == GX_TRIANGLES) {
    vtxCount -= vtxCount % 3;
    u16 v = 0;
#if defined(__aarch64__) || defined(RL_NX_PC_NEON)
    static constexpr u16 kTriRamp[8] = {0, 1, 2, 3, 4, 5, 6, 7};
    const uint16x8_t ramp = vld1q_u16(kTriRamp);
    for (; v + 8 <= vtxCount; v += 8) {
      vst1q_u16(dst + v, vaddq_u16(vdupq_n_u16(static_cast<u16>(vtxStart + v)), ramp));
    }
#endif
    for (; v < vtxCount; ++v) {
      dst[v] = static_cast<u16>(vtxStart + v);
    }
    return vtxCount;
  }
  if (prim == GX_TRIANGLEFAN) {
    dst[0] = vtxStart;
    dst[1] = static_cast<u16>(vtxStart + 1);
    dst[2] = static_cast<u16>(vtxStart + 2);
    dst += 3;
    for (u16 v = 3; v < vtxCount; ++v) {
      const u16 idx = static_cast<u16>(vtxStart + v);
      dst[0] = vtxStart;
      dst[1] = static_cast<u16>(idx - 1);
      dst[2] = idx;
      dst += 3;
    }
    return (u32(vtxCount) - 2u) * 3u;
  }
  if (prim == GX_LINES || prim == GX_LINESTRIP || prim == GX_POINTS) {
    dst[0] = 0;
    dst[1] = 1;
    dst[2] = 3;
    dst[3] = 3;
    dst[4] = 2;
    dst[5] = 0;
    return 6u;
  }
  UNLIKELY FATAL("unsupported primitive type {}", static_cast<u32>(prim));
}

u16 prepare_idx_buffer_original(ByteBuffer& buf, GXPrimitive prim, u16 vtxStart, u16 vtxCount) noexcept {
  const u32 numIndices = calc_idx_count(prim, vtxCount);
  if (numIndices == 0) {
    return 0;
  }
  const size_t bytes = size_t(numIndices) * sizeof(u16);
  buf.reserve_extra(bytes);
  u16* dst = reinterpret_cast<u16*>(buf.data() + buf.size());
  write_idx_direct(dst, prim, vtxStart, vtxCount);
  buf.commit_written(bytes);
  return static_cast<u16>(numIndices);
}

// RL-NX: Preserve synthetic line/point indices, unsupported-opcode diagnostics, and large-draw fallback.
u16 prepare_idx_buffer(ByteBuffer& buf,GXPrimitive prim,u16 base,u16 vertices) noexcept {
 if(s_indexPatterns.load(std::memory_order_relaxed)) {
  patterns::Kind kind{};bool supported=true;
  switch(prim){case GX_QUADS:kind=patterns::Kind::Quads;break;case GX_TRIANGLES:kind=patterns::Kind::Triangles;break;
   case GX_TRIANGLEFAN:kind=patterns::Kind::Fan;break;case GX_TRIANGLESTRIP:kind=patterns::Kind::Strip;break;default:supported=false;}
  u16 n=0;
  if(supported&&patterns::append(buf,kind,base,vertices,n)) {
   s_indexCalls.fetch_add(1,std::memory_order_relaxed);s_indexBytes.fetch_add(uint64_t(n)*2,std::memory_order_relaxed);
   if(base)s_indexRebased.fetch_add(1,std::memory_order_relaxed);return n;
  }
  s_indexFallbacks.fetch_add(1,std::memory_order_relaxed);
 }
 return prepare_idx_buffer_original(buf,prim,base,vertices);
}

// GX FIFO opcodes - use CP_ prefix to avoid clashing with GXCommandList.h macros
constexpr u8 CP_CMD_NOP = GX_NOP;
constexpr u8 CP_CMD_LOAD_CP_REG = GX_LOAD_CP_REG;
constexpr u8 CP_CMD_LOAD_XF_REG = GX_LOAD_XF_REG;
constexpr u8 CP_CMD_LOAD_INDX_A = GX_LOAD_INDX_A;
constexpr u8 CP_CMD_LOAD_INDX_B = GX_LOAD_INDX_B;
constexpr u8 CP_CMD_LOAD_INDX_C = GX_LOAD_INDX_C;
constexpr u8 CP_CMD_LOAD_INDX_D = GX_LOAD_INDX_D;
constexpr u8 CP_CMD_CALL_DL = GX_CMD_CALL_DL;
constexpr u8 CP_CMD_INVAL_VTX = GX_CMD_INVL_VC;
constexpr u8 CP_CMD_LOAD_BP_REG = GX_LOAD_BP_REG & GX_OPCODE_MASK;

// Primitive type mask
constexpr u8 CP_OPCODE_MASK = GX_OPCODE_MASK;
constexpr u8 CP_VAT_MASK = GX_VAT_MASK;

struct FogRangeLutKey {
  std::array<u16, 10> rangeK;
  f32 rangeCenter;
  f32 renderWidth;
  u32 targetWidth;

  bool operator==(const FogRangeLutKey&) const = default;
};

struct FogRangeLutEntry {
  FogRangeLutKey key;
  std::vector<f32> factors;
};

constexpr size_t MaxFogRangeLuts = 32;
std::vector<FogRangeLutEntry> sFogRangeLuts;

struct DrawCache {
  uint64_t targetLayoutKey = 0;
  PipelineConfig config{};
  ShaderInfo shaderInfo{};
  gfx::PipelineRef pipelineRef{};
  gfx::PipelineRef uberRef{};    // the ubershader pipeline for the same fixed-function state
  bool specializedReady = false; // pipelineRef is built (it stays so)
  bool uniformUber = false;      // uniformRange holds the ubershader's block
  GXBindGroups bindGroups{};
  uint64_t bindGeneration = 0;
  GXVtxFmt fmt = GX_MAX_VTXFMT;
  u8 lineMode = 0;
  bool tiles = false; // RL-NX (Stage173)
  bool hasPipeline = false;
  bool configValid = false; // RL-NX (Stage175): config describes the current material
  gfx::Range uniformRange{};
  u32 materialOffset = UINT32_MAX;
  gfx::Range fogRange{};
  FogRangeLutKey fogRangeKey{};
  bool hasFogRange = false;
  GXVtxFmt lastDrawFmt = GX_MAX_VTXFMT;
  u32 zFreezePlaneGen = ~0u; // plane in the current uniform
  u32 nbtCacheGen = ~0u;     // GXState::nbtCache in the current uniform
};
DrawCache sDrawCache;

// RL-NX (Stage175): exact memory of the last materials. A heavy frame changes pipeline state about 400 times but moves among few
// materials; each change rebuilt a 2.2 KB description and hashed it. The key holds every register and state field that
// populate_pipeline_config reads (raw where the decoding is a pure function of the register), and is compared in full: the
// hash only picks the slot. Unlike the Stage162 cache (148 KB of descriptions, searched after they were built) nothing is built
// on a hit and a lookup reads about 7 cache lines. Hoth: 99.8% of the materials were seen before; 64 direct slots found 66% of
// them, 128 sets of two about 96%. R2_STATE_VERIFY rebuilds on every hit and compares.
struct MaterialKey {
  static constexpr u32 kMax = 144; // 16 TEV stages and 8 texgens need 142
  u32 n = 0;
  u32 w[kMax];
  void put(u32 v) noexcept { w[n++] = v; }
};
struct MaterialSlot {
  MaterialKey key{};
  ShaderInfo info{};
  gfx::PipelineRef pipelineRef{}, uberRef{};
  gfx::PipelineRef pieceRef{}; // RL-NX (Stage186): the piece version, asked for when two pieces first could share a draw
  u8 piece = 0;                // 0 not asked for, 1 being built, 2 ready
};
constexpr u32 kMaterialSets = 128;
MaterialSlot sMaterials[kMaterialSets][2];
struct MaterialTag { u32 hash[2]; } sMaterialTags[kMaterialSets]; // so that only the slot that can match is read
u8 sMaterialOld[kMaterialSets];                                   // the way to replace
MaterialSlot* sMaterialNow = nullptr;                              // RL-NX (Stage186): the current pipeline's slot, or null
const bool sMaterialsOn = [] { const char* e = std::getenv("R2_MATERIAL_MEMO"); return !e || *e != '0'; }();
const bool sMaterialsVerify = [] { const char* e = std::getenv("R2_STATE_VERIFY"); return e && *e && *e != '0'; }();

// RL-NX (Stage121): Per-frame 2-way storage array deduplication cache (512 sets x 2 ways = 1024 entries).
// Eliminates redundant gfx::push_storage() memcpys when repeated meshes/particles/lasers re-bind
// the same MEM1 array base in the same frame. Invalidated on CP_CMD_INVAL_VTX, invalidate_vertices(),
// clear_draw_cache(), or frame advance, plus verified with a 3-point 64-bit content probe on every hit.
struct FrameArrayUploadEntry {
  const void* data = nullptr;
  uint32_t size = 0;
  uint32_t epoch = 0;
  uint64_t p0 = 0, p1 = 0, p2 = 0;
  gfx::Range range{};
};
struct FrameArrayUploadSet {
  FrameArrayUploadEntry way[2]{};
  uint8_t nextWay = 0;
};
constexpr uint32_t kFrameArrayCacheSets = 512;
FrameArrayUploadSet sFrameArrayCache[kFrameArrayCacheSets]{};
uint32_t sFrameArrayEpoch = 1;
uint32_t sFrameArrayFrame = UINT32_MAX;

inline void invalidate_frame_array_cache() noexcept {
  if (++sFrameArrayEpoch == 0) {
    for (auto& set : sFrameArrayCache) {
      set.way[0].epoch = 0;
      set.way[1].epoch = 0;
    }
    sFrameArrayEpoch = 1;
  }
}

inline void probe_array_3pt(const uint8_t* p, uint32_t sz, uint64_t& p0, uint64_t& p1, uint64_t& p2) noexcept {
  if (sz >= 24) {
    std::memcpy(&p0, p, 8);
    std::memcpy(&p1, p + ((sz >> 1) & ~7u), 8);
    std::memcpy(&p2, p + sz - 8, 8);
  } else {
    p0 = p1 = p2 = 0;
    if (sz >= 8) std::memcpy(&p0, p, 8);
    else if (sz > 0) std::memcpy(&p0, p, sz);
    if (sz >= 16) std::memcpy(&p1, p + 8, 8);
  }
}

// RL-NX (Stage172): diagnostic builds only: how much of the array upload is already in this frame's buffer (whole or in
// part), a grown resend, or byte-identical to the previous frame.
#ifdef RL_NX_ARRAY_CENSUS
static void array_census(uintptr_t a, uint32_t size, uint32_t epoch, uint32_t frame) {
  static std::map<uintptr_t, uintptr_t> runs; // start -> end, this epoch
  static std::unordered_map<uintptr_t, std::pair<uint32_t, uint64_t>> prev;
  static uint32_t ep = 0, frames = 0, last = 0;
  static uint64_t t[6]{};
  if (ep != epoch) { runs.clear(); ep = epoch; ++t[5]; }
  if (frame != last) {
    last = frame;
    if (++frames == 60) {
      Log.info("[census172] per frame KiB: sent {} covered {} whole {} same_as_before {}; calls {} epochs {}", t[0] / 61440, t[1] / 61440,
               t[2] / 61440, t[3] / 61440, t[4] / 60, t[5] / 60);
      frames = 0; std::memset(t, 0, sizeof(t));
    }
  }
  uint64_t covered = 0; const uintptr_t e = a + size;
  auto it = runs.upper_bound(a); if (it != runs.begin()) --it;
  uintptr_t s0 = a, e0 = e;
  while (it != runs.end() && it->first <= e) {
    if (it->second >= a) {
      const auto lo = std::max(a, it->first), hi = std::min(e, it->second);
      if (hi > lo) covered += hi - lo;
      if (it->first <= a && it->second >= e) t[2] += size;
      s0 = std::min(s0, it->first); e0 = std::max(e0, it->second); it = runs.erase(it);
    } else ++it;
  }
  runs[s0] = e0;
  uint64_t h = 1469598103934665603ull; const auto* p = reinterpret_cast<const uint8_t*>(a);
  for (uint32_t i = 0; i + 8 <= size; i += 8) { uint64_t v; std::memcpy(&v, p + i, 8); h = (h ^ v) * 1099511628211ull; h ^= h >> 29; }
  auto& q = prev[a]; if (q.first == size && q.second == h) t[3] += size; q = {size, h};
  t[0] += size; t[1] += covered; ++t[4];
}
#endif
// RL-NX (Stage173): large interleaved vertex arrays that the game fills while it draws. Hoth's terrain keeps one buffer of
// 220 KB: every few hundred tiles it appends vertices, invalidates the vertex cache and draws, and each of the four attributes
// names the buffer with its own base (+0, +3, +4, +8). Sending every attribute from the start each time copied it about 15
// times a frame, most of all array traffic. Here one copy per frame serves every base inside it and only grows. The bytes
// already sent are compared with memory after every invalidation; if one changed the array is sent again.
struct GrowingArray {
  const uint8_t* base = nullptr; // null: free
  uint32_t size = 0, cap = 0;    // bytes sent, bytes reserved
  uint32_t epoch = 0;
  uint32_t offset = 0;           // in the storage buffer
  uint8_t* dst = nullptr;
  std::vector<uint8_t> shadow;   // what was sent (the staging memory is slow to read)
};
constexpr uint32_t kGrowingMin = 32768;
static GrowingArray sGrowing[4];
static struct { const uint8_t* base; uint32_t size; } sGrownSizes[16]{}; // the size an array reached before: room to reserve
static uint32_t sGrownNext = 0, sGrowingNext = 0;
uint64_t sGrowing173[5]{}; // served from the copy, bytes appended, arrays started, changed underneath, moved past a recorded pass

static void forget_growing_arrays() noexcept { // a new frame: another staging buffer
  for (auto& g : sGrowing) {
    if (!g.base) continue;
    bool known = false;
    for (auto& k : sGrownSizes) if (k.base == g.base) { k.size = std::max(g.size, k.size - k.size / 16u); known = true; break; }
    if (!known) sGrownSizes[sGrownNext++ & 15u] = {g.base, g.size};
    g.base = nullptr;
  }
}
static bool place_growing(GrowingArray& g) noexcept { // new room, with what was sent so far
  gfx::Range r;
  g.dst = gfx::reserve_storage(g.cap, r);
  if (!g.dst) { g.base = nullptr; return false; }
  g.offset = r.offset;
  if (g.size) std::memcpy(g.dst, g.shadow.data(), g.size);
  return true;
}
static bool push_growing(const uint8_t* data, uint32_t size, uint32_t epoch, gfx::Range& out) noexcept {
  GrowingArray* hit = nullptr;
  for (auto& g : sGrowing) {
    if (!g.base || data < g.base || data >= g.base + g.size || size_t(data - g.base) + size > g.cap) continue;
    if (g.epoch != epoch) {
      rlnxTerrainWait(g.base, g.size);
      if (std::memcmp(g.shadow.data(), g.base, g.size) != 0) { ++sGrowing173[3]; g.base = nullptr; continue; }
      g.epoch = epoch;
    } else {
      // no invalidation since: the same three samples as any other array
      const uint32_t at = uint32_t(data - g.base), n = std::min(size, g.size - at);
      uint64_t a[3], b[3];
      probe_array_3pt(data, n, a[0], a[1], a[2]);
      probe_array_3pt(g.shadow.data() + at, n, b[0], b[1], b[2]);
      if (a[0] != b[0] || a[1] != b[1] || a[2] != b[2]) { ++sGrowing173[3]; g.base = nullptr; continue; }
    }
    hit = &g;
    break;
  }
  if (!hit) {
    for (auto& g : sGrowing) if (!g.base) { hit = &g; break; }
    if (!hit) hit = &sGrowing[sGrowingNext++ & 3u];
    uint32_t cap = size + 64u; // the other attributes' bases lie a few bytes further
    for (const auto& k : sGrownSizes) if (k.base == data) cap = std::max(cap, k.size + 4096u);
    hit->base = data;
    hit->size = 0;
    hit->cap = (cap + 255u) & ~255u;
    hit->epoch = epoch;
    if (hit->shadow.size() < hit->cap) hit->shadow.resize(hit->cap);
    if (!place_growing(*hit)) return false;
    ++sGrowing173[2];
  }
  auto& g = *hit;
  const uint32_t at = uint32_t(data - g.base), end = at + size;
  if (end > g.size) {
    if (!gfx::storage_open(g.offset)) {
      ++sGrowing173[4];
      if (!place_growing(g)) return false;
    }
    // through the shadow, so that both hold the same bytes whatever the game thread writes meanwhile
    std::memcpy(g.shadow.data() + g.size, g.base + g.size, end - g.size);
    std::memcpy(g.dst + g.size, g.shadow.data() + g.size, end - g.size);
    sGrowing173[1] += end - g.size;
    g.size = end;
  }
  ++sGrowing173[0];
  out = {g.offset + at, size};
  return true;
}
inline gfx::Range push_storage_dedup(const void* data, uint32_t size) noexcept {
  rlnxTerrainWait(data, size); // RL-NX (Stage173): terrain vertices are built by jobs
  const uint32_t curFrame = gfx::current_frame();
  if (sFrameArrayFrame != curFrame) {
    sFrameArrayFrame = curFrame;
    invalidate_frame_array_cache();
    forget_growing_arrays(); // RL-NX (Stage173)
  }
#if defined(RL_NX_PCTEST) // RL-NX (Stage173): R2_COMPARE
  if (rt::g_pcSide)
#endif
  if (size >= kGrowingMin) {
    gfx::Range r;
    if (push_growing(static_cast<const uint8_t*>(data), size, sFrameArrayEpoch, r)) return r;
  }
  const uintptr_t addr = reinterpret_cast<uintptr_t>(data);
  const uint32_t setIdx = static_cast<uint32_t>((addr >> 5) ^ (addr >> 14)) & (kFrameArrayCacheSets - 1u);
  auto& set = sFrameArrayCache[setIdx];
  const auto* bytes = static_cast<const uint8_t*>(data);
  const uint32_t ep = sFrameArrayEpoch;
  for (int w = 0; w < 2; ++w) {
    const auto& e = set.way[w];
    if (e.epoch == ep && e.data == data && e.size >= size) {
      uint64_t p0, p1, p2;
      probe_array_3pt(bytes, e.size, p0, p1, p2);
      if (p0 == e.p0 && p1 == e.p1 && p2 == e.p2) [[likely]] {

#ifdef __SWITCH__
        s145::traffic.reused+=size;
#endif
        return e.range;
      }
    }
  }
#ifdef RL_NX_ARRAY_CENSUS
  array_census(addr, size, ep, curFrame);
#endif
  const gfx::Range range = gfx::push_storage(bytes, size);
  uint64_t p0, p1, p2;
  probe_array_3pt(bytes, size, p0, p1, p2);

#ifdef __SWITCH__
  if (s145::enabled.load(std::memory_order_relaxed)) s145::traffic.miss(curFrame,addr,size,p0,p1,p2);
#endif
  // Prefer overwriting an existing entry for the same data pointer (grown size) or invalid way.
  int victim = -1;
  for (int w = 0; w < 2; ++w) {
    if (set.way[w].epoch != ep || set.way[w].data == data) { victim = w; break; }
  }
  if (victim < 0) {
    victim = set.nextWay;
    set.nextWay ^= 1u;
  }
  set.way[victim] = {data, size, ep, p0, p1, p2, range};
  return range;
}
// RL-NX: Stage69 immutable plans are FIFO-owned copies; active only for their tagged draw.
struct PreparedInput { rlnx::gxprep::InputPlan plan{};u32 version=0;uint64_t checked=~0ull;bool compatible=false; };
PreparedInput sPreparedInputs[8]{};
const rlnx::gxprep::InputPlan* sActiveInputPlan=nullptr;
GXVtxFmt sActiveInputFmt=GX_MAX_VTXFMT; // RL-NX: Stage69 scoped plan is format-specific.

FogRangeLutKey fog_range_lut_key() noexcept {
  const auto& state = g_gxState.fog;
  const f32 logicalWidth = std::max(g_gxState.logicalViewport.width, 1.f);
  const f32 renderWidth = std::max(g_gxState.renderViewport.width, 1.f);
  return {
      .rangeK = state.rangeK,
      .rangeCenter = ((static_cast<f32>(state.rangeCenter) - g_gxState.logicalViewport.left) / logicalWidth) * 2.f -
                     1.f + (g_gxState.renderViewport.left / renderWidth) * 2.f,
      .renderWidth = renderWidth,
      .targetWidth = gfx::get_render_target_size().x,
  };
}

std::vector<f32> build_fog_range_lut(const FogRangeLutKey& key) {
  std::array<f32, 10> rangeK;
  for (u32 i = 0; i < rangeK.size(); ++i) {
    const u32 source = (i & ~1u) | (1u - (i & 1u));
    rangeK[i] = static_cast<f32>(key.rangeK[source]) / 64.f;
  }

  std::vector<f32> lut(key.targetWidth);
  for (u32 x = 0; x < key.targetWidth; ++x) {
    const f32 screenX = ((static_cast<f32>(x) + 0.5f) / key.renderWidth) * 2.f - 1.f;
    const f32 offset = screenX - key.rangeCenter;
    const f32 rangeIndex = std::clamp(9.f - std::abs(offset) * 9.f, 0.f, 9.f);
    const u32 lower = static_cast<u32>(rangeIndex);
    const u32 upper = std::min(lower + 1, 9u);
    const f32 fraction = rangeIndex - static_cast<f32>(lower);
    const f32 k = std::max(rangeK[lower] * (1.f - fraction) + rangeK[upper] * fraction, 0.000001f);
    lut[x] = std::sqrt(offset * offset + k * k) / k;
  }
  return lut;
}

const std::vector<f32>& resolve_fog_range_lut(const FogRangeLutKey& key) {
  for (const auto& entry : sFogRangeLuts) {
    if (entry.key == key) {
      return entry.factors;
    }
  }
  if (sFogRangeLuts.size() == MaxFogRangeLuts) {
    sFogRangeLuts.erase(sFogRangeLuts.begin());
  }
  sFogRangeLuts.emplace_back(FogRangeLutEntry{key, build_fog_range_lut(key)});
  return sFogRangeLuts.back().factors;
}

gfx::Range push_fog_range_lut(const FogRangeLutKey& key) {
  const auto& lut = resolve_fog_range_lut(key);
  return gfx::push_storage(reinterpret_cast<const u8*>(lut.data()), lut.size() * sizeof(f32));
}

u8 line_mode_for_prim(GXPrimitive prim) noexcept {
  switch (prim) {
  case GX_LINES:
    return 1;
  case GX_LINESTRIP:
    return 2;
  case GX_POINTS:
    return 3;
  default:
    return 0;
  }
}

// zfreeze reference plane. Hardware gives primitives drawn with GenMode zfreeze the depth slope of
// the last triangle rasterized without it (games send one for the purpose, often with
// GX_CULL_ALL). Like Dolphin, take the last three vertices of each triangle draw made with
// zfreeze off, transform them as the vertex shader does, and keep their plane in render target
// pixels.
float read_component(const u8* p, GXCompType type, u8 frac, bool le) noexcept {
  const auto rd16 = [&](const u8* q) -> u16 { return le ? u16(q[0] | (q[1] << 8)) : u16((q[0] << 8) | q[1]); };
  const float scale = 1.f / static_cast<float>(1u << frac);
  switch (type) {
  case GX_U8:
    return static_cast<float>(p[0]) * scale;
  case GX_S8:
    return static_cast<float>(static_cast<s8>(p[0])) * scale;
  case GX_U16:
    return static_cast<float>(rd16(p)) * scale;
  case GX_S16:
    return static_cast<float>(static_cast<s16>(rd16(p))) * scale;
  case GX_F32: {
    const u32 v = le ? u32(p[0] | (p[1] << 8) | (p[2] << 16) | (u32(p[3]) << 24))
                     : u32((u32(p[0]) << 24) | (p[1] << 16) | (p[2] << 8) | p[3]);
    return std::bit_cast<float>(v);
  }
  default:
    return 0.f;
  }
}

// Where a vertex format keeps its position (and per-vertex matrix index), from the current
// vertex descriptor and attribute format.
struct PosLayout {
  bool valid = false;
  u32 posOffset = 0;
  GXAttrType posType = GX_NONE;
  GXCompType compType = GX_F32;
  u8 cnt = 3, size = 4, frac = 0;
  int mtxIdxOffset = -1; // GX_VA_PNMTXIDX in the vertex, or -1: the CP's current matrix
  const u8* array = nullptr;
  u32 arraySize = 0, arrayStride = 0;
  bool arrayLe = false;
};

// RL-NX (Stage129/132): always_inline pos_layout() to eliminate 48B struct return call overhead on every draw.
__attribute__((always_inline)) inline PosLayout pos_layout(GXVtxFmt fmt) noexcept {
  const auto& state = g_gxState;
  const auto& vtxFmt = state.vtxFmts[fmt];
  PosLayout l;
  if(sActiveInputPlan && fmt==sActiveInputFmt) { // RL-NX: Stage69 reuse shared input layout, bind array memory live.
    const auto& p=*sActiveInputPlan;const auto& a=state.arrays[GX_VA_POS];
    l.valid=p.posType!=0;l.posOffset=p.posOffset;l.posType=static_cast<GXAttrType>(p.posType);
    l.compType=static_cast<GXCompType>(p.compType);l.cnt=p.components;l.size=p.componentSize;l.frac=p.frac;
    l.mtxIdxOffset=p.matrixOffset;l.array=static_cast<const u8*>(a.data);l.arraySize=a.size;
    l.arrayStride=a.stride;l.arrayLe=a.le;return l;
  }
  // RL-NX (Stage106): Cache decoded vtxDesc[0..9] + attrFmt per GXVtxFmt (eliminates 9-attr scan + switch per draw).
  const auto posType = state.vtxDesc[GX_VA_POS];
  if (posType == GX_NONE) {
    return l;
  }
  struct PosDescCache {
    u64 inputGen = 0;
    u32 posOffset = 0;
    int mtxIdxOffset = -1;
    u8 cnt = 0, size = 0;
  };
  static PosDescCache s_posCache[GX_MAX_VTXFMT]{};
  auto& pc = s_posCache[fmt];
  const auto& attrFmt = vtxFmt.attrs[GX_VA_POS];
  // RL-NX (Stage124): Single inputGeneration compare replaces 9-attr vtxDesc loop on every draw.
  if (pc.inputGen != state.inputGeneration) [[unlikely]] {
    u32 offset = 0;
    int mtxOff = -1;
    if (const auto t0 = state.vtxDesc[GX_VA_PNMTXIDX]; t0 != GX_NONE) {
      mtxOff = 0;
      offset += (t0 == GX_INDEX16) ? 2u : 1u;
    }
    for (int i = GX_VA_TEX0MTXIDX; i < GX_VA_POS; ++i) {
      const auto t = state.vtxDesc[i];
      if (t != GX_NONE) {
        offset += (t == GX_INDEX16) ? 2u : 1u;
      }
    }
    pc.posOffset = offset;
    pc.mtxIdxOffset = mtxOff;
    pc.cnt = comp_cnt_count(GX_VA_POS, attrFmt.cnt);
    pc.size = comp_type_size(GX_VA_POS, attrFmt.type);
    pc.inputGen = state.inputGeneration;
  }
  l.mtxIdxOffset = pc.mtxIdxOffset;
  l.posOffset = pc.posOffset;
  l.posType = posType;
  l.compType = attrFmt.type;
  l.cnt = pc.cnt;
  l.size = pc.size;
  l.frac = attrFmt.frac;
  const auto& array = state.arrays[GX_VA_POS];
  l.array = static_cast<const u8*>(array.data);
  l.arraySize = array.size;
  l.arrayStride = array.stride;
  l.arrayLe = array.le;
  l.valid = true;
  return l;
}

bool layout_position(const PosLayout& l, const u8* vtx, Vec4<float>& out) noexcept {
  const u8* src = vtx + l.posOffset;
  bool le = false;
  if (l.posType == GX_INDEX8 || l.posType == GX_INDEX16) {
    const u32 idx = l.posType == GX_INDEX8 ? src[0] : (u32(src[0]) << 8 | src[1]);
    const u32 at = idx * l.arrayStride;
    if (l.array == nullptr || at > l.arraySize || u32(l.size) * l.cnt > l.arraySize - at) {
      return false;
    }
    src = l.array + at;
    le = l.arrayLe;
  }
  out = {read_component(src, l.compType, l.frac, le), read_component(src + l.size, l.compType, l.frac, le),
         l.cnt == 3 ? read_component(src + 2 * l.size, l.compType, l.frac, le) : 0.f, 1.f};
  return true;
}

// XF matrix row / 3 -> the position matrix the vertex shader uses (postex_mtx)
const Mat3x4<float>& position_matrix(u32 mtx) noexcept {
  static const Mat3x4<float> identity{{1.f, 0.f, 0.f, 0.f}, {0.f, 1.f, 0.f, 0.f}, {0.f, 0.f, 1.f, 0.f}};
  if (mtx < MaxPnMtx) {
    return g_gxState.pnMtx[mtx].pos;
  }
  if (mtx < MaxPnMtx + MaxTexMtx) {
    return g_gxState.texMtxs[mtx - MaxPnMtx];
  }
  return identity; // GX_IDENTITY
}

u32 vertex_matrix(const PosLayout& l, const u8* vtx) noexcept {
  return l.mtxIdxOffset >= 0 ? vtx[l.mtxIdxOffset] / 3u : g_gxState.currentPnMtx;
}

Vec4<float> transform(const Mat3x4<float>& m, const Vec4<float>& p) noexcept {
  const auto dot4 = [](const Vec4<float>& a, const Vec4<float>& b) {
    return a[0] * b[0] + a[1] * b[1] + a[2] * b[2] + a[3] * b[3];
  };
  return {dot4(p, m.m0), dot4(p, m.m1), dot4(p, m.m2), 1.f};
}

// Model-view position of one vertex of raw vertex data, as the vertex shader computes it.
bool vertex_mv_pos(const PosLayout& l, const u8* vtx, Vec4<float>& out) noexcept {
  Vec4<float> pos;
  if (!l.valid || !layout_position(l, vtx, pos)) {
    return false;
  }
  out = transform(position_matrix(vertex_matrix(l, vtx)), pos);
  return true;
}

// Widescreen (AuroraSetDisplayAspect): how much wider the render target is than the logical
// frame buffer it stands for.
float widescreen_factor() noexcept {
  if (g_gxState.viewportPolicy == AURORA_VIEWPORT_NATIVE) {
    return 1.f;
  }
  // (every draw asks: recomputed only when the target size changes)
  static Vec2<uint32_t> lastTarget{0, 0};
  static float lastK = 1.f;
  const auto target = gfx::get_render_target_size();
  if (target.x == lastTarget.x && target.y == lastTarget.y) {
    return lastK;
  }
  lastTarget = target;
  const auto [logicalWidth, logicalHeight] = logical_fb_size();
  if (logicalWidth == 0 || logicalHeight == 0 || target.x == 0 || target.y == 0) {
    return lastK = 1.f;
  }
  const float k = (static_cast<float>(target.x) / static_cast<float>(target.y)) /
                  (static_cast<float>(logicalWidth) / static_cast<float>(logicalHeight));
  return lastK = std::abs(k - 1.f) < 0.002f ? 1.f : k;
}

// Horizontal projection scale for a draw on a widened target: 3D gets the wider field of view;
// 2D keeps its logical aspect, centered (HUD, menus, text), unless the draw spans the whole
// viewport width (backgrounds, fades, letterbox bars, render-to-texture passes), which stretch.
// Letterboxed frames with letterboxFill: how much the presentation stretches them vertically
// (the logical frame buffer's height over the XFB's lines), 1 otherwise. Only clearly letterboxed
// frames (cinematics at 304 lines, not gameplay's 450).
float letterbox_factor() noexcept {
  if (!g_gxState.letterboxFill || g_gxState.xfbHeight == 0) {
    return 1.f;
  }
  const float logicalHeight = static_cast<float>(logical_fb_size().y);
  const float lines = static_cast<float>(g_gxState.xfbHeight);
  return lines < logicalHeight * 0.85f ? logicalHeight / lines : 1.f;
}

struct ProjScale {
  float x = 1.f, y = 1.f, xOffset = 1.f, xAdd = 0.f, yAdd = 0.f;
};

// The scales the scene's (centered) perspective projection got last: screen-position sprites
// follow them.
ProjScale sScenePersp;

// A screen-position sprite: one additive quad in normalized device coordinates (identity
// orthographic projection), e.g. the engine glows (Rogue Leader's red halos around ships'
// engines) and lens flares a game places where its 3D projection puts a point. Its position
// comes from the scene's projection, its size is laid out for 4:3. (Additive only: 2D pieces
// laid out in 4:3 keep the usual treatment.)
bool is_screen_sprite(GXPrimitive prim, u32 vtxCount) noexcept {
  const auto& s = g_gxState;
  const auto& p = s.proj;
  return s.projType == GX_ORTHOGRAPHIC && prim == GX_QUADS && vtxCount == 4 && p.m0[0] == 1.f && p.m1[1] == 1.f &&
         p.m0[3] == 0.f && p.m1[3] == 0.f && s.blendMode == GX_BM_BLEND && s.blendFacDst == GX_BL_ONE;
}

// HUD anchoring: a piece whose center is this far out (NDC) and that stays on one side.
constexpr float HudAnchorCenter = 0.45f;

// Projection scales for a draw on a widened target (and in a letterboxed frame stretched to fill
// it). 3D keeps the framing the game had along the axis that fits and opens up the other: wider
// field of view on a wider target, taller for cinematics that are wider than the display.
ProjScale perspective_scale(float k, float v) noexcept {
  // A projection the game already made for the wider target (its own camera aspect widened,
  // so that it also culls for it) stays as it is. (Exactly the logical aspect times the
  // widening: other aspects, e.g. letterboxed cutscene cameras, are the game's own.)
  const float p0 = g_gxState.proj.m0[0], p2 = g_gxState.proj.m1[1];
  const auto [logicalWidth, logicalHeight] = logical_fb_size();
  const float logicalAspect = static_cast<float>(logicalWidth) / static_cast<float>(std::max(logicalHeight, 1u));
  // Its off-center shift (e.g. the HUD radar's camera, aimed at a corner) still follows the
  // 4:3 layout the rest of the HUD keeps.
  // HUD anchoring: a camera aimed off-center (its axis at x_ndc = -p1, the 4:3 layout) at a
  // side moves with the 2D HUD it belongs to.
  float xAdd = 0.f;
  if (g_gxState.hudAnchoring && p0 != 0.f) {
    const float center = -g_gxState.proj.m0[2];
    if (center > HudAnchorCenter) {
      xAdd = 1.f - 1.f / k;
    } else if (center < -HudAnchorCenter) {
      xAdd = 1.f / k - 1.f;
    }
  }
  // A letterboxed frame's own camera: the logical aspect times the letterbox stretch (4:3 *
  // 480/304 = 2.105 for 304-line cinematics). It is the game's, also on a display of about that
  // aspect: a 2.12:1 window passed the 1% test below and such frames were squeezed by 1 / v
  // (cards and movies stopped short of the top and bottom).
  const bool letterboxCamera =
      v > 1.f && p0 != 0.f && std::abs(std::abs(p2 / p0) / (logicalAspect * v) - 1.f) < 0.002f;
  if (!letterboxCamera && p0 != 0.f && std::abs(std::abs(p2 / p0) / (logicalAspect * k) - 1.f) < 0.01f) {
    return {1.f, 1.f / v, 1.f / k, xAdd};
  }
  // others the game widened itself (AuroraSetWidenedAspects)
  for (u32 i = 0; !letterboxCamera && p0 != 0.f && i < g_gxState.widenedAspectCount; ++i) {
    if (std::abs(std::abs(p2 / p0) / g_gxState.widenedAspects[i] - 1.f) < 0.002f) {
      return {1.f, 1.f / v, 1.f / k, xAdd};
    }
  }
  // shown k times wider and v times taller than the game drew it for
  const float r = k / v;
  return r >= 1.f ? ProjScale{1.f / r, 1.f, 1.f, xAdd} : ProjScale{1.f, r, 1.f, xAdd};
}

// The picture of a letterboxed frame, drawn for a copy: cinematics render a 640x264 EFB in the
// anti-aliased pixel format, copy it to a texture and stretch that into the short XFB (Rogue
// Leader's crawl, cutscenes and credits). 2D drawn there is part of the picture (the credits'
// names), so it opens with the picture as the picture's 3D does (perspective_scale: k wider and
// v taller than it was drawn for) instead of keeping its 4:3 size around the middle of its
// viewport - a 640x480 one, whose middle row (240) lies below the 264-line picture's (132): the
// credits shrank by 304/480 toward the bottom, and their lines vanished a third of the way down
// the screen (the game drops a line as it leaves the picture's top).
constexpr float AaEfbHeight = 264.f;

ProjScale letterbox_picture_scale(float k, float v) noexcept {
  const float r = k / v;
  if (r >= 1.f) {
    return {1.f / r, 1.f};
  }
  // taller than drawn for: about the picture's middle row
  const auto& vp = g_gxState.logicalViewport;
  const float cy = vp.height > 0.f ? 1.f - 2.f * (AaEfbHeight * 0.5f - vp.top) / vp.height : 0.f;
  return {1.f, r, 1.f, 0.f, cy * (1.f - r)};
}

// 2D keeps its logical shape, centered (HUD, menus, text), unless the draw spans the whole
// viewport width (backgrounds, fades, letterbox bars, render-to-texture passes), which stretches.
// A screen-position sprite keeps its 4:3 shape around its own center, and its center goes where
// the scene's projection was moved: x' = x / k + cx (sx - 1 / k), likewise y with v.
ProjScale ortho_scale(GXVtxFmt fmt, const u8* verts, u32 vtxCount, u32 vtxSize, GXPrimitive prim, float k,
                      float v) noexcept {
  if (g_gxState.screenSpace2D) {
    return {};
  }
  const auto& proj = g_gxState.proj;
  const PosLayout layout = pos_layout(fmt);
  float minX = 1e30f, maxX = -1e30f, minY = 1e30f, maxY = -1e30f;
  for (u32 i = 0; i < vtxCount; ++i) {
    Vec4<float> mv;
    if (!vertex_mv_pos(layout, verts + i * vtxSize, mv)) {
      return {1.f / k, 1.f / v};
    }
    const float w = proj.m3[0] * mv[0] + proj.m3[1] * mv[1] + proj.m3[2] * mv[2] + proj.m3[3];
    const float x = proj.m0[0] * mv[0] + proj.m0[1] * mv[1] + proj.m0[2] * mv[2] + proj.m0[3];
    const float y = proj.m1[0] * mv[0] + proj.m1[1] * mv[1] + proj.m1[2] * mv[2] + proj.m1[3];
    const float ndc = w != 0.f ? x / w : x;
    const float ndcY = w != 0.f ? y / w : y;
    minX = std::min(minX, ndc);
    maxX = std::max(maxX, ndc);
    minY = std::min(minY, ndcY);
    maxY = std::max(maxY, ndcY);
  }
  if (minX <= -0.95f && maxX >= 0.95f) {
    return {};
  }
  if (v > 1.f && g_gxState.pixelFmt == GX_PF_RGB565_Z16) {
    return letterbox_picture_scale(k, v);
  }
  const float center = (minX + maxX) * 0.5f;
  if (is_screen_sprite(prim, vtxCount)) {
    const float cy = (minY + maxY) * 0.5f;
    return {1.f / k, 1.f / v, 1.f, center * (sScenePersp.x - 1.f / k), cy * (sScenePersp.y - 1.f / v)};
  }
  // HUD anchoring: x_ndc' = (x_ndc +- 1) / k -+ 1 keeps the piece's distance to its edge
  if (g_gxState.hudAnchoring && minX >= 0.f && center > HudAnchorCenter) {
    return {1.f / k, 1.f / v, 1.f, 1.f - 1.f / k};
  }
  if (g_gxState.hudAnchoring && maxX <= 0.f && center < -HudAnchorCenter) {
    return {1.f / k, 1.f / v, 1.f, 1.f / k - 1.f};
  }
  return {1.f / k, 1.f / v};
}

// A render-to-texture pass: drawn into a viewport narrower than the frame that is the source
// rectangle of a texture copy (Rogue Leader's shadow maps: the craft's and the AT-ATs'
// silhouettes, orthographic, in 128x128 / 256x256 viewports at the frame's top left, copied to
// textures every frame). On a widened target its logical viewport stretches k times wider and
// the copy narrows it back, so it must be drawn as the game drew it: as 2D it was kept at its 4:3
// shape (narrower by 1 / k in the texture: shadows too narrow, toward the middle), as 3D it got
// a k times wider view.
bool render_to_texture_viewport() noexcept {
  const auto& vp = g_gxState.logicalViewport;
  if (vp.width >= static_cast<float>(logical_fb_size().x) * 0.9f) {
    return false; // the frame itself (copies of the whole EFB: refraction, the targeting computer)
  }
  const bool rtt = std::any_of(g_gxState.rttRects.begin(), g_gxState.rttRects.end(), [&](const gfx::ClipRect& r) {
    return r.width > 0 && std::abs(vp.left - static_cast<float>(r.x)) <= 2.f &&
           std::abs(vp.top - static_cast<float>(r.y)) <= 2.f && std::abs(vp.width - static_cast<float>(r.width)) <= 2.f &&
           std::abs(vp.height - static_cast<float>(r.height)) <= 2.f;
  });
  if (rtt) { // logged once per viewport (the first few)
    static std::array<std::array<float, 4>, 8> logged{};
    static u32 count = 0;
    const std::array<float, 4> key{vp.left, vp.top, vp.width, vp.height};
    if (count < logged.size() && std::find(logged.begin(), logged.begin() + count, key) == logged.begin() + count) {
      logged[count++] = key;
      Log.info("render-to-texture viewport {}x{} at ({}, {}): drawn without widescreen scaling", vp.width, vp.height,
               vp.left, vp.top);
    }
  }
  return rtt;
}

ProjScale widescreen_scale(GXVtxFmt fmt, const u8* verts, u32 vtxCount, u32 vtxSize, GXPrimitive prim) noexcept {
  const float k = widescreen_factor();
  const float v = k == 1.f ? 1.f : letterbox_factor();
  if (k == 1.f && v == 1.f) {
    sScenePersp = {};
    return {};
  }
  if (render_to_texture_viewport()) {
    return {};
  }
  if (g_gxState.projType != GX_ORTHOGRAPHIC) {
    const ProjScale ps = perspective_scale(k, v);
    if (std::abs(g_gxState.proj.m0[2]) < 0.01f && std::abs(g_gxState.proj.m1[2]) < 0.01f) {
      sScenePersp = ps;
    }
    return ps;
  }
  return ortho_scale(fmt, verts, vtxCount, vtxSize, prim, k, v);
}

// GX_AURORA_SET_FILL_SCREEN: the draw's extent on the target (NDC with the scales in ps, less the
// shift its projection carries for part of the frame) and, if it covers most of the target but
// an edge stops inside it, scales on top of ps that move that edge out: along each axis
// [a, b] -> [min(a, -1), max(b, 1)].
ProjScale fill_screen_scale(ProjScale ps, GXVtxFmt fmt, const u8* verts, u32 vtxCount, u32 vtxSize) noexcept {
  const auto& s = g_gxState;
  // the x and y rows as apply_widescreen_scale leaves them
  const Vec4<float> m0 = s.proj.m0 * Vec4{ps.x, ps.x, ps.x * ps.xOffset, ps.x} +
                         s.proj.m3 * Vec4{ps.xAdd, ps.xAdd, ps.xAdd, ps.xAdd};
  const Vec4<float> m1 = s.proj.m1 * Vec4{ps.y, ps.y, ps.y, ps.y} + s.proj.m3 * Vec4{ps.yAdd, ps.yAdd, ps.yAdd, ps.yAdd};
  // the carried shift as the scales moved it (perspective: it sits in the z column)
  const float shiftX = s.fillShiftX * ps.x * (s.projType == GX_ORTHOGRAPHIC ? 1.f : ps.xOffset);
  const float shiftY = s.fillShiftY * ps.y;
  const PosLayout layout = pos_layout(fmt);
  float minX = 1e30f, maxX = -1e30f, minY = 1e30f, maxY = -1e30f;
  for (u32 i = 0; i < vtxCount; ++i) {
    Vec4<float> mv;
    if (!vertex_mv_pos(layout, verts + i * vtxSize, mv)) {
      return ps;
    }
    const auto dot = [&mv](const Vec4<float>& r) { return r[0] * mv[0] + r[1] * mv[1] + r[2] * mv[2] + r[3] * mv[3]; };
    const float w = dot(s.proj.m3);
    if (w <= 1e-6f) {
      return ps; // reaches behind the camera
    }
    const float x = dot(m0) / w - shiftX, y = dot(m1) / w - shiftY;
    minX = std::min(minX, x);
    maxX = std::max(maxX, x);
    minY = std::min(minY, y);
    maxY = std::max(maxY, y);
  }
  if (maxX - minX < 1.f || maxY - minY < 1.f || maxX <= -1.f || minX >= 1.f || maxY <= -1.f || minY >= 1.f) {
    return ps; // not most of the target
  }
  // ndc' = f * (ndc - shift) + t + shift, on top of the scales so far
  const auto fit = [](float a, float b, float shift, float& scale, float& add) {
    const float a2 = std::min(a, -1.f), b2 = std::max(b, 1.f);
    if (a2 == a && b2 == b) {
      return;
    }
    const float f = (b2 - a2) / (b - a), t = a2 - f * a;
    scale *= f;
    add = add * f + t + shift - f * shift;
  };
  fit(minX, maxX, shiftX, ps.x, ps.xAdd);
  fit(minY, maxY, shiftY, ps.y, ps.yAdd);
  return ps;
}

// The zfreeze reference: what the plane needs of the last triangle drawn without zfreeze, taken
// at that draw (state may change before a zfreeze draw comes, e.g. the matrix index) and turned
// into a plane only when one does - most frames have none.
struct ZFreezeRef {
  bool pending = false;
  bool sameMtx = false; // RL-NX (Stage122): skip redundant mtx[1..2] copies when no per-vertex matrix index.
  bool projCached = false; // RL-NX (Stage125): cache shader_projection() across draws with unchanged projection.
  u64 cachedPosMtxGen = 0;
  u32 cachedMtxIdx = ~0u;
  u64 cachedProjGen = 0; // RL-NX (Stage129): O(1) projGen check replaces 28B memcmp + 5 float compares per draw.
  // RL-NX (Stage133): Cache PosLayout & viewport across draws with unchanged fmt/inputGen/posArray/viewport.
  GXVtxFmt cachedFmt = GX_MAX_VTXFMT;
  u64 cachedInputGen = ~0ull;
  const void* cachedPosBase = nullptr;
  u32 cachedPosStride = 0;
  u32 cachedOrigPosOffset = 0;
  bool hasCachedLayout = false;
  float cachedZnear = -1e30f, cachedZfar = -1e30f;
  PosLayout layout;
  u32 vtxSize = 0;
  std::array<u8, 3 * 256> verts{};
  Mat3x4<float> mtx[3];
  Mat4x4<float> proj; // as the vertex shader gets it
  double depthBase = 0.0, depthRange = 1.0;
  gfx::Viewport vp;
};
ZFreezeRef sZRef;
// RL-NX (R2_ZFREEZE_LOG=1): how many draws have taken their depth from the plane, and how many of those were
// logged. File-statics so the two Log.info lines below stay one per draw and not one per frame.
static unsigned long s_zfreezeDraws = 0, s_zfreezeLogged = 0;

Mat4x4<float> shader_projection() noexcept {
  // the projection as fill_uniform hands it to the vertex shader
  auto proj = g_gxState.proj;
  if constexpr (UseReversedZ) {
    proj.m2 = proj.m2 * Vec4{-1.f, -1.f, -1.f, -1.f};
  } else {
    proj.m2 = proj.m2 + proj.m3;
  }
  apply_widescreen_scale(proj);
  return proj;
}

// RL-NX (Stage152): Inline fixed-size position copy eliminates out-of-line memmove in note_zfreeze_reference_layout.
static inline void copy_zref_pos(u8* __restrict dst, const u8* __restrict lastVerts, u32 po, u32 vtxSize,
                                 u32 posBytes) noexcept {
  const u8* v0 = lastVerts + po;
  const u8* v1 = v0 + vtxSize;
  const u8* v2 = v1 + vtxSize;
  switch (posBytes) {
  case 1u:
    // RL-NX (Stage166): Handle GX_INDEX8 (1B) and u8/s8 XYZ (3B) inline (eliminates 1,556 memmove samples).
    dst[0] = v0[0];
    dst[1] = v1[0];
    dst[2] = v2[0];
    return;
  case 2u:
    std::memcpy(dst + 0, v0, 2);
    std::memcpy(dst + 2, v1, 2);
    std::memcpy(dst + 4, v2, 2);
    return;
  case 3u:
    std::memcpy(dst + 0, v0, 3);
    std::memcpy(dst + 3, v1, 3);
    std::memcpy(dst + 6, v2, 3);
    return;
  case 4u:
    std::memcpy(dst + 0, v0, 4);
    std::memcpy(dst + 4, v1, 4);
    std::memcpy(dst + 8, v2, 4);
    return;
  case 6u:
    std::memcpy(dst + 0, v0, 6);
    std::memcpy(dst + 6, v1, 6);
    std::memcpy(dst + 12, v2, 6);
    return;
  case 8u:
    std::memcpy(dst + 0, v0, 8);
    std::memcpy(dst + 8, v1, 8);
    std::memcpy(dst + 16, v2, 8);
    return;
  case 12u:
    std::memcpy(dst + 0, v0, 12);
    std::memcpy(dst + 12, v1, 12);
    std::memcpy(dst + 24, v2, 12);
    return;
  default:
    std::memcpy(dst + 0 * posBytes, v0, posBytes);
    std::memcpy(dst + 1 * posBytes, v1, posBytes);
    std::memcpy(dst + 2 * posBytes, v2, posBytes);
    return;
  }
}

// RL-NX (Stage104/124/152): Compact position-only vertex copy + posMtxGen cache cuts memmove in note_zfreeze_reference_layout.
void note_zfreeze_reference_layout(const PosLayout& layout, const u8* lastVerts, u32 vtxSize) noexcept {
  auto& z = sZRef;
  z.layout = layout;
  if (!z.layout.valid || 3 * vtxSize > z.verts.size()) {
    z.pending = false;
    return;
  }
  if (z.layout.mtxIdxOffset < 0) [[likely]] {
    const u32 posBytes = (z.layout.posType == GX_INDEX8)   ? 1u
                       : (z.layout.posType == GX_INDEX16) ? 2u
                                                          : u32(z.layout.cnt) * z.layout.size;
    copy_zref_pos(z.verts.data(), lastVerts, z.layout.posOffset, vtxSize, posBytes);
    z.layout.posOffset = 0;
    z.vtxSize = posBytes;
    const u32 mi = g_gxState.currentPnMtx;
    if (!z.sameMtx || z.cachedPosMtxGen != g_gxState.posMtxSlotGen[mi] || z.cachedMtxIdx != mi) { // RL-NX (Stage162): per-slot gen
      z.mtx[0] = position_matrix(mi);
      z.cachedPosMtxGen = g_gxState.posMtxSlotGen[mi];
      z.cachedMtxIdx = mi;
      z.sameMtx = true;
    }
  } else {
    std::memcpy(z.verts.data(), lastVerts, 3 * vtxSize);
    z.vtxSize = vtxSize;
    z.sameMtx = false;
    for (u32 i = 0; i < 3; ++i) {
      z.mtx[i] = position_matrix(vertex_matrix(z.layout, z.verts.data() + i * vtxSize));
    }
  }
  // RL-NX (Stage125/129): O(1) projGen check skips shader_projection() + 64B copy + memcmp when projection is unchanged.
  if (z.cachedProjGen != g_gxState.projGen) [[unlikely]] {
    z.proj = shader_projection();
    z.cachedProjGen = g_gxState.projGen;
    z.projCached = true;
  }
  const auto& lvp = g_gxState.logicalViewport;
  if (z.cachedZnear != lvp.znear || z.cachedZfar != lvp.zfar) [[unlikely]] {
    z.depthBase = UseReversedZ ? 1.0 - lvp.zfar : lvp.znear;
    z.depthRange = lvp.zfar - lvp.znear;
    z.cachedZnear = lvp.znear;
    z.cachedZfar = lvp.zfar;
  }
  const auto& rvp = g_gxState.renderViewport;
  // RL-NX (Stage158): Inline scalar viewport check replaces out-of-line memcmp on every draw.
  if (z.vp.left != rvp.left || z.vp.top != rvp.top || z.vp.width != rvp.width || z.vp.height != rvp.height) [[unlikely]] {
    z.vp = rvp;
  }
  z.pending = true;
}

// RL-NX (Stage167): set while replaying a draw whose immediate successor, with no state between, overwrites the
// reference triangle and NBT cache before anything can read them.
static bool sRefSuperseded = false;
// RL-NX (Stage168): the same for the reference triangle alone, across state changes: the bridge marked this draw because
// a later triangle draw replaces the triangle and no command between them can switch zfreeze on (native::mark_reference).
static bool sZRefSuperseded = false;
// RL-NX (Stage168): [pm-168] totals. FIFO thread only; perfmon reads them unsynchronised, as sBatch156.
// [0] references kept [1] references skipped [2] BP writes [3] unchanged BP [4] XF registers [5] unchanged XF
// [6] CP writes [7] unchanged CP [8] NBT copies [9] NBT conversions
static uint64_t sTotals168[10]{};
static uint64_t sTotals175[4]{}; // RL-NX (Stage175): pipeline state changes, of them remembered; uniforms built; wrong memories

void note_zfreeze_reference(GXVtxFmt fmt, const u8* lastVerts, u32 vtxSize) noexcept {
  // RL-NX (Stage158): Active zFreeze uses the pre-freeze reference plane; draws while zFreeze is on never replace it.
  if (g_gxState.zFreeze) [[unlikely]] return;
  auto& z = sZRef;
  const auto& posArr = g_gxState.arrays[GX_VA_POS];
  // RL-NX (Stage133/152): Fast path skips pos_layout(fmt) + 48B layout copy for ALL mtxIdxOffset < 0 formats
  // (GX_INDEX16, GX_INDEX8, GX_DIRECT incl. Hoth terrain strips) when fmt/inputGen/posArray are unchanged.
  if (z.hasCachedLayout && z.cachedFmt == fmt && z.cachedInputGen == g_gxState.inputGeneration &&
      z.cachedPosBase == posArr.data && z.cachedPosStride == posArr.stride && !sActiveInputPlan &&
      z.layout.valid && z.layout.mtxIdxOffset < 0 && 3 * vtxSize <= z.verts.size()) [[likely]] {
    const u32 posBytes = z.vtxSize;
    copy_zref_pos(z.verts.data(), lastVerts, z.cachedOrigPosOffset, vtxSize, posBytes);
    const u32 mi = g_gxState.currentPnMtx;
    if (!z.sameMtx || z.cachedPosMtxGen != g_gxState.posMtxSlotGen[mi] || z.cachedMtxIdx != mi) { // RL-NX (Stage162): per-slot gen
      z.mtx[0] = position_matrix(mi);
      z.cachedPosMtxGen = g_gxState.posMtxSlotGen[mi];
      z.cachedMtxIdx = mi;
      z.sameMtx = true;
    }
    if (z.cachedProjGen != g_gxState.projGen) [[unlikely]] {
      z.proj = shader_projection();
      z.cachedProjGen = g_gxState.projGen;
      z.projCached = true;
    }
    const auto& lvp = g_gxState.logicalViewport;
    if (z.cachedZnear != lvp.znear || z.cachedZfar != lvp.zfar) [[unlikely]] {
      z.depthBase = UseReversedZ ? 1.0 - lvp.zfar : lvp.znear;
      z.depthRange = lvp.zfar - lvp.znear;
      z.cachedZnear = lvp.znear;
      z.cachedZfar = lvp.zfar;
    }
    const auto& rvp = g_gxState.renderViewport;
    // RL-NX (Stage158): Inline scalar viewport check replaces out-of-line memcmp on every draw.
    if (z.vp.left != rvp.left || z.vp.top != rvp.top || z.vp.width != rvp.width || z.vp.height != rvp.height) [[unlikely]] {
      z.vp = rvp;
    }
    z.pending = true;
    return;
  }
  const PosLayout pl = pos_layout(fmt);
  z.cachedFmt = fmt;
  z.cachedInputGen = g_gxState.inputGeneration;
  z.cachedPosBase = posArr.data;
  z.cachedPosStride = posArr.stride;
  z.cachedOrigPosOffset = pl.posOffset;
  z.hasCachedLayout = !sActiveInputPlan;
  note_zfreeze_reference_layout(pl, lastVerts, vtxSize);
}

// The binormal / tangent cache (GXState::nbtCache): a draw whose format has NBT normals leaves its
// last vertex's binormal and tangent behind, as the vertex unit holds them; draws without them
// that need them (emboss texgens, texgens from the binormal / tangent) read those.
// RL-NX (Stage168): the draw keeps the raw bytes only. Most scenes never read them, so the six conversions and the compare
// run in flush_nbt(), called before any draw whose shader reads the cache. The bytes are copied at the draw, because the
// normal array may change afterwards.
struct NbtRaw {
  bool pending = false;
  GXCompType type = GX_F32;
  u8 frac = 0, size = 0;
  bool le = false;
  u8 raw[24]{}; // binormal at 0, tangent at 12
};
static NbtRaw sNbtRaw;

static inline void copy_nbt_raw(u8* dst, const u8* src, u32 size) noexcept {
  if (size == 4u) std::memcpy(dst, src, 12);
  else if (size == 2u) std::memcpy(dst, src, 6);
  else std::memcpy(dst, src, 3);
}

void flush_nbt() noexcept {
  auto& n = sNbtRaw;
  if (!n.pending) return;
  n.pending = false;
  ++sTotals168[9];
  const auto read3 = [&](const u8* p) {
    return Vec4<float>{read_component(p, n.type, n.frac, n.le), read_component(p + n.size, n.type, n.frac, n.le),
                       read_component(p + 2 * n.size, n.type, n.frac, n.le), 0.f};
  };
  const Vec4<float> binormal = read3(n.raw), tangent = read3(n.raw + 12);
  auto& cache = g_gxState.nbtCache;
  if (std::memcmp(&cache[0], &binormal, sizeof binormal) != 0 || std::memcmp(&cache[1], &tangent, sizeof tangent) != 0) {
    cache[0] = binormal;
    cache[1] = tangent;
    ++g_gxState.nbtCacheGen;
  }
}

void note_nbt(GXVtxFmt fmt, const u8* lastVert) noexcept {
  const auto& state = g_gxState;
  const auto type = state.vtxDesc[GX_VA_NRM];
  const auto& nrmFmt = state.vtxFmts[fmt].attrs[GX_VA_NRM];
  if (type == GX_NONE || nrmFmt.cnt == GX_NRM_XYZ) {
    return;
  }
  // RL-NX (Stage117/124): Cache NBT offset per GXVtxFmt keyed on single inputGeneration (eliminates 10-attr loop).
  struct NbtDescCache {
    u64 inputGen = 0;
    u32 offset = 0;
    u32 size = 0;
  };
  static NbtDescCache s_nbtCache[GX_MAX_VTXFMT]{};
  auto& nc = s_nbtCache[fmt];
  if (nc.inputGen != state.inputGeneration) [[unlikely]] {
    u32 off = 0;
    for (int i = GX_VA_PNMTXIDX; i < GX_VA_NRM; ++i) {
      const auto attr = static_cast<GXAttr>(i);
      const auto t = state.vtxDesc[i];
      if (t == GX_DIRECT) {
        const auto& f = state.vtxFmts[fmt].attrs[i];
        off += comp_type_size(attr, f.type) * comp_cnt_count(attr, f.cnt);
      } else if (t == GX_INDEX8 || t == GX_INDEX16) {
        off += t == GX_INDEX8 ? 1 : 2;
      }
    }
    nc.offset = off;
    nc.size = comp_type_size(GX_VA_NRM, nrmFmt.type);
    nc.inputGen = state.inputGeneration;
  }
  const u8* src = lastVert + nc.offset;
  const u32 size = nc.size;
  const u8* b = nullptr;
  const u8* t = nullptr;
  bool le = false;
  if (type == GX_DIRECT) {
    b = src + 3 * size;
    t = src + 6 * size;
  } else {
    const auto& array = state.arrays[GX_VA_NRM];
    const u8* data = static_cast<const u8*>(array.data);
    const u32 idxSize = type == GX_INDEX8 ? 1 : 2;
    const auto index = [&](u32 n) { return idxSize == 1 ? u32(src[n]) : (u32(src[2 * n]) << 8 | src[2 * n + 1]); };
    // NBT3: three indices (normal, binormal, tangent) of 3-component entries; NBT: one index of a
    // 9-component entry
    const u32 bAt = nrmFmt.cnt == GX_NRM_NBT3 ? index(1) * array.stride : index(0) * array.stride + 3 * size;
    const u32 tAt = nrmFmt.cnt == GX_NRM_NBT3 ? index(2) * array.stride : index(0) * array.stride + 6 * size;
    if (data == nullptr || bAt > array.size || tAt > array.size || 3 * size > array.size - bAt ||
        3 * size > array.size - tAt) {
      return;
    }
    b = data + bAt;
    t = data + tAt;
    le = array.le;
  }
  auto& n = sNbtRaw; // RL-NX (Stage168)
  n.type = nrmFmt.type;
  n.frac = nrmFmt.frac;
  n.size = static_cast<u8>(size);
  n.le = le;
  copy_nbt_raw(n.raw, b, size);
  copy_nbt_raw(n.raw + 12, t, size);
  n.pending = true;
  ++sTotals168[8];
}

// The draw's shader reads GXState::nbtCache (ShaderInfo::nbtCache, a superset: any enabled texgen)
bool reads_nbt_cache(GXVtxFmt fmt) noexcept {
  const auto& state = g_gxState;
  if (state.vtxDesc[GX_VA_NRM] != GX_NONE && state.vtxFmts[fmt].attrs[GX_VA_NRM].cnt != GX_NRM_XYZ) {
    return false;
  }
  for (u32 i = 0; i < state.numTexGens && i < MaxTexCoord; ++i) {
    const auto& tcg = state.tcgs[i];
    if ((tcg.type >= GX_TG_BUMP0 && tcg.type <= GX_TG_BUMP7) || tcg.src == GX_TG_BINRM || tcg.src == GX_TG_TANGENT) {
      return true;
    }
  }
  return false;
}

// RL-NX (R2_ZFREEZE_GUARD=1): a zfreeze draw writes the reference plane's depth into the whole primitive, so a
// plane that is not a depth function is not a small error - it is a whole-screen constant. Run 4
// (11252026-1025) logged the planes and they are not depths at all: `-3185723047936 -144038467919679361385152643072
// 546779655190486643832283874000371712`, and `-555531554548543596752385909702262784 -inf inf` on the next one.
// Those clamp to 1.0 (or to NaN) over the whole viewport, which is the far end of this port's reversed depth: every
// depth-tested draw behind it is rejected while the undepth-tested stars, sprites and HUD still paint. The guard
// rejects a fit that is not a plane and writes the flat far depth a backdrop should write instead (0.0), which
// cannot reject anything. Default off: it is a candidate fix, not proven on hardware.
namespace {
bool zfreeze_plane_sane(double a, double b, double c) noexcept {
  // A depth slope is per pixel in a 640x480-ish target: |a| and |b| above 1 mean depth 1.0 within one pixel, and
  // |c| above 2 is outside the depth range at the origin. Anything beyond that came from a near-zero determinant.
  return std::isfinite(a) && std::isfinite(b) && std::isfinite(c) && std::fabs(a) <= 1.0 && std::fabs(b) <= 1.0 &&
         std::fabs(c) <= 2.0;
}
void zfreeze_plane_flat(const char* why) noexcept {
  // RL-NX: on by default since the SD layout change (2026-11-26); R2_ZFREEZE_GUARD=0 turns it off (diagnostic only).
  static const bool guard = [] {
    const char* e = getenv("R2_ZFREEZE_GUARD");
    return !(e != nullptr && *e == '0');
  }();
  if (!guard) {
    return; // keep the previous plane, as this code always did
  }
  static unsigned replaced = 0;
  if (++replaced <= 8 || replaced % 2000 == 0) {
    Log.info("zfreeze plane rejected: {} ({} so far); flat far depth written instead", why, replaced);
  }
  g_gxState.zFreezePlane = {0.f, 0.f, 0.f, 0.f};
  ++g_gxState.zFreezePlaneGen;
}
} // namespace

void update_zfreeze_plane() noexcept {
  auto& z = sZRef;
  if (!z.pending) {
    return;
  }
  z.pending = false;
  double sx[3], sy[3], sz[3];
  for (u32 i = 0; i < 3; ++i) {
    Vec4<float> pos;
    if (!layout_position(z.layout, z.verts.data() + i * z.vtxSize, pos)) {
      zfreeze_plane_flat("vertex unreadable");
      return;
    }
    const Vec4<float> mv = transform(z.sameMtx ? z.mtx[0] : z.mtx[i], pos);
    double clip[4];
    for (int r = 0; r < 4; ++r) {
      const auto& row = z.proj[r];
      clip[r] = double(row[0]) * mv[0] + double(row[1]) * mv[1] + double(row[2]) * mv[2] + double(row[3]);
    }
    if (clip[2] >= 0.0 && clip[2] <= clip[3]) {
      clip[2] = std::clamp(clip[3] * z.depthBase + clip[2] * z.depthRange, 0.0, clip[3]);
    }
    if (clip[3] == 0.0) {
      zfreeze_plane_flat("w == 0");
      return;
    }
    const double invW = 1.0 / clip[3];
    sx[i] = z.vp.left + (clip[0] * invW + 1.0) * 0.5 * z.vp.width;
    sy[i] = z.vp.top + (1.0 - clip[1] * invW) * 0.5 * z.vp.height;
    sz[i] = clip[2] * invW;
    // RL-NX: a w this small is what turned the plane into 1e26 - the reference triangle was all but at the eye.
    if (!std::isfinite(sx[i]) || !std::isfinite(sy[i]) || !std::isfinite(sz[i]) || std::fabs(invW) > 1e6) {
      zfreeze_plane_flat("vertex off the screen or w near 0");
      return;
    }
  }
  // depth = a * x + b * y + c through the three screen-space vertices
  const double dx1 = sx[1] - sx[0], dy1 = sy[1] - sy[0], dz1 = sz[1] - sz[0];
  const double dx2 = sx[2] - sx[0], dy2 = sy[2] - sy[0], dz2 = sz[2] - sz[0];
  const double det = dx1 * dy2 - dx2 * dy1;
  if (det == 0.0 || !std::isfinite(det)) {
    zfreeze_plane_flat("degenerate reference triangle");
    return;
  }
  const double a = (dz1 * dy2 - dz2 * dy1) / det;
  const double b = (dx1 * dz2 - dx2 * dz1) / det;
  const double c = sz[0] - a * sx[0] - b * sy[0];
  if (!zfreeze_plane_sane(a, b, c)) {
    zfreeze_plane_flat("slope or offset out of range");
    return;
  }
  g_gxState.zFreezePlane = {static_cast<float>(a), static_cast<float>(b), static_cast<float>(c), 0.f};
  ++g_gxState.zFreezePlaneGen;
}
} // namespace

static void handle_draw(u8 cmd, ByteReader& reader) noexcept;
static void handle_aurora(ByteReader& reader) noexcept;
// RL-NX: Stage 67 typed records call the same state and draw handlers as the legacy FIFO.
template<bool Grid141=false>
static void draw_prim(GXPrimitive,GXVtxFmt,u16,ByteReader&,const rlnx::gxprep::InputPlan* =nullptr) noexcept; // RL-NX: Stage69.
static bool handle_decoded(ByteReader& reader) noexcept;


ProcessResult process(const u8* data, u32 size) noexcept {
  if(native::active())native::violation(true); // RL-NX: Stage71 no hidden legacy decoder fallback.
  ZoneScoped;
  ByteReader reader{{data, size}};

  while (!reader.empty()) {
    const u8 cmd = reader.read<u8>();
    u8 opcode = cmd & CP_OPCODE_MASK;

    switch (opcode) {
    case rlnx::gxdecode::Opcode: // RL-NX: Stage 67 process-local records, never public GX bytes.
      if(handle_decoded(reader))return {static_cast<u32>(reader.offset()),true};
      break;
    case CP_CMD_NOP:
      continue;

    case CP_CMD_LOAD_BP_REG: {
      const u32 value = reader.read<u32>();
      // RL-NX (Stage164): Inline BP 0xFE + unchanged-register fast-reject skips cross-TU handle_bp().
      const u32 regId = value >> 24;
      if (regId == 0xFEu) {
        g_gxState.bpRegCache[0xFE] = value & 0x00FFFFFFu;
      } else if (g_gxState.bpRegCache[0xFE] == 0x00FFFFFFu &&
                 regId != 0x52u && regId != 0x65u && regId != 0x45u &&
                 g_gxState.bpRegValid.test(regId) && g_gxState.bpRegCache[regId] == value) [[likely]] {
      } else {
        handle_bp(value);
        if (regId == GX_BP_REG_DRAWDONE) {
          return {static_cast<u32>(reader.offset()), true};
        }
      }
      break;
    }

    case CP_CMD_LOAD_CP_REG: {
      const u8 addr = reader.read<u8>();
      handle_cp(addr, reader.read<u32>());
      break;
    }

    case CP_CMD_LOAD_XF_REG: {
      const u32 header = reader.read<u32>();
      const u32 count = ((header >> 16) & 0xFFFF) + 1;
      const u16 addr = header & 0xFFFF;
      handle_xf(addr, reader.take(count * sizeof(u32)));
      break;
    }

    case CP_CMD_LOAD_INDX_A:
    case CP_CMD_LOAD_INDX_B:
    case CP_CMD_LOAD_INDX_C:
    case CP_CMD_LOAD_INDX_D: {
      ZoneScopedN("LOAD_INDX");
      const u32 arrayType = GX_POS_MTX_ARRAY + (opcode - CP_CMD_LOAD_INDX_A) / 0x08;
      const u16 srcArrayIdx = reader.read<u16>();
      const u16 addrLen = reader.read<u16>();

      const u16 len = (addrLen >> 12) + 1;
      const u16 dstAddr = addrLen & 0x0FFF;
      auto const& array = g_gxState.arrays[arrayType];
      const u32 srcOffset = static_cast<u32>(srcArrayIdx) * array.stride;
      const u32 srcSize = static_cast<u32>(len) * sizeof(u32);
      AURORA_ASSERT(array.data != nullptr, "indexed XF load from unmapped array {}", arrayType);
      AURORA_ASSERT(srcOffset <= array.size && srcSize <= array.size - srcOffset,
                    "indexed XF load outside array {}: offset={}, size={}, array size={}", arrayType, srcOffset,
                    srcSize, array.size);
      auto const* srcData = static_cast<const u8*>(array.data) + srcOffset;
      if (!copy_xf_data(dstAddr, srcData, len, array.le ? std::endian::little : std::endian::big)) {
#ifndef NDEBUG
        Log.debug("Unimplemented indexed XF load (opcode 0x{:02X}, dstAddr=%04x)", opcode, dstAddr);
#endif
      }
      break;
    }

    case CP_CMD_CALL_DL: {
      // Call display list: 8 bytes (address + size)
      Log.warn("Ignoring nested GX_CMD_CALL_DL");
      reader.skip(8);
      break;
    }

    case CP_CMD_INVAL_VTX: {
      for (auto& array : g_gxState.arrays) {
        array.cachedRange = {};
      }
      invalidate_frame_array_cache(); // RL-NX (Stage121)
      g_gxState.dirty |= DirtyImmediates;
      break;
    }

    case GX_AURORA: {
      handle_aurora(reader);
      break;
    }

    // Draw commands: 0x80-0xBF
    case GX_DRAW_QUADS:
    case GX_DRAW_TRIANGLES:
    case GX_DRAW_TRIANGLE_STRIP:
    case GX_DRAW_TRIANGLE_FAN:
    case GX_DRAW_LINES:
    case GX_DRAW_LINE_STRIP:
    case GX_DRAW_POINTS: {
      handle_draw(cmd, reader);
      break;
    }

    default:
      // Check if it's a draw command (0x80-0xBF range)
      if (cmd >= 0x80) {
        handle_draw(cmd, reader);
      } else {
        // Hex dump surrounding bytes for debugging
        {
          const size_t pos = reader.offset();
          size_t dumpStart = (pos > 17) ? pos - 17 : 0;
          size_t dumpEnd = (pos + 16 < size) ? pos + 16 : size;
          std::string hex;
          for (size_t i = dumpStart; i < dumpEnd; i++) {
            if (i == pos - 1)
              hex += fmt::format("[{:02x}]", data[i]);
            else
              hex += fmt::format(" {:02x}", data[i]);
          }
          Log.error("  hex dump (pos {}-{}):{}", dumpStart, dumpEnd - 1, hex);
        }
        FATAL("command_processor: unknown opcode 0x{:02X} at pos {}", cmd, reader.offset() - 1);
      }
      break;
    }
  }
  return {size, false};
}

[[noreturn]] static void handle_draw_overrun(size_t totalVtxBytes, const ByteReader& reader) noexcept {
  // Hex dump around the draw command for debugging
  const size_t pos = reader.offset();
  const size_t size = reader.size();
  const u8* data = reader.data();
  size_t cmdPos = pos - 2 - 1; // opcode byte position (before vtxCount and pos++)
  size_t dumpStart = (cmdPos > 16) ? cmdPos - 16 : 0;
  size_t dumpEnd = (cmdPos + 32 < size) ? cmdPos + 32 : size;
  std::string hex;
  for (size_t i = dumpStart; i < dumpEnd; i++) {
    if (i == cmdPos)
      hex += fmt::format("[{:02x}]", data[i]);
    else
      hex += fmt::format(" {:02x}", data[i]);
  }
  Log.error("  hex dump around draw cmd (pos {}-{}):{}", dumpStart, dumpEnd - 1, hex);
  FATAL("draw vertex data overrun: need {} bytes at pos {}, have {}", totalVtxBytes, pos, reader.remaining());
}

static u32 calc_vtx_size(GXVtxFmt fmt) noexcept {
  // RL-NX (Stage158): Cache all 8 GXVtxFmt strides per inputGeneration so alternating formats never rescan 21 attrs.
  static u64 sGen = ~0ull;
  static u8 sValidMask = 0;
  static u32 sSizes[8]{};
  const u32 idx = static_cast<u32>(fmt) & 7u;
  if (sGen == g_gxState.inputGeneration && (sValidMask & (1u << idx))) [[likely]] {
    const u32 cached = sSizes[idx];
    g_gxState.lastVtxFmt = fmt;
    g_gxState.lastVtxSize = cached;
    return cached;
  }
  if (sGen != g_gxState.inputGeneration) {
    sGen = g_gxState.inputGeneration;
    sValidMask = 0;
  }
  u32 vtxSize = 0;
  const auto& vtxFmt = g_gxState.vtxFmts[fmt];
  for (int i = GX_VA_PNMTXIDX; i <= GX_VA_TEX7; ++i) {
    const auto& attrFmt = vtxFmt.attrs[i];
    switch (g_gxState.vtxDesc[i]) {
    case GX_NONE:
      break;
    case GX_DIRECT: {
      const auto attr = static_cast<GXAttr>(i);
      vtxSize += comp_type_size(attr, attrFmt.type) * comp_cnt_count(attr, attrFmt.cnt);
      break;
    }
    case GX_INDEX8:
      vtxSize += i == GX_VA_NRM && attrFmt.cnt == GX_NRM_NBT3 ? 3 : 1;
      break;
    case GX_INDEX16:
      vtxSize += i == GX_VA_NRM && attrFmt.cnt == GX_NRM_NBT3 ? 6 : 2;
      break;
    }
  }
  sSizes[idx] = vtxSize;
  sValidMask |= static_cast<u8>(1u << idx);
  g_gxState.lastVtxFmt = fmt;
  g_gxState.lastVtxSize = vtxSize;
  return vtxSize;
}

// RL-NX (Stage132): Cached bitmask of GX_INDEX8/GX_INDEX16 attributes keyed on state.inputGeneration
// eliminates repeated 12-attribute vtxDesc scans in push_gx_draw, draw_prim, and draw_mesh.
__attribute__((always_inline)) inline u16 indexed_attr_mask(const GXState& state) noexcept {
  static u64 sGen = 0;
  static u16 sMask = 0;
  if (sGen != state.inputGeneration) [[unlikely]] {
    u16 m = 0;
    for (int i = GX_VA_POS; i <= GX_VA_TEX7; ++i) {
      if (state.vtxDesc[i] == GX_INDEX8 || state.vtxDesc[i] == GX_INDEX16) {
        m |= static_cast<u16>(1u << (i - GX_VA_POS));
      }
    }
    sMask = m;
    sGen = state.inputGeneration;
  }
  return sMask;
}

#ifdef __SWITCH__
// RL-NX (Stage156): Per-4-vertex matrix-pool draw batching state for append_grid().
static struct MtxBatch156 {
  bool active = false;
  DrawData* draw = nullptr;
  // RL-NX (Stage156f/172): never merge again into a flushed fixed-table batch. Known by its uniform offset, which only
  // that draw uses this frame; the draw's address changes when the command list grows.
  u32 flushedUniform = UINT32_MAX;
  u32 slot = 0;
  u32 lastMtxWord = 0;
  alignas(16) u8 header224[224]{};
  u32 wordCount = 0; // RL-NX (Stage162): fixed static buffer replaces std::vector<u32> (max 4096 quads + 1 slot word)
  u32 words[4097]{};
} sMtxBatch;

static uint64_t sBatch172[2]{}; // RL-NX (Stage172): [0] table size differs from the draw, [1] merge into a finished table refused
static inline bool has_fixed_table(const DrawData* d) noexcept {
  if (d->uniformRange.offset != sMtxBatch.flushedUniform) [[likely]] return false;
  if (++sBatch172[1] <= 8) Log.warn("matrix table: merge into a finished batch refused ({} vertices)", d->vtxCount);
  return true;
}
static uint64_t sBatch156[10]{}; // RL-NX (Stage156c): [0]=hits [1]=flushes [2]=r_dirty [3]=r_tex [4]=r_nopool [5]=r_mask [6]=r_vtx [7]=r_cap [8]=r_prev [9]=r_other

// RL-NX (Stage186): piece draws (piece_batch.hpp)

const bool sPiecesOn = [] { const char* e = std::getenv("R2_PIECES"); return !e || *e != '0'; }();
static uint64_t sPieces186[6]{}; // draws, pieces in them, shader not ready, other state differs, no room, lost
static struct PieceBatch186 {
  DrawData* draw = nullptr; // the mesh draw a piece may join; null: none
  bool open = false;        // it is a piece draw already
  u32 frame = 0, vertices = 0, indices = 0, count = 0;
  rlnx::pieces::Record records[rlnx::pieces::kMaxPieces];
  u32 table[(rlnx::pieces::kMaxVertices + 4u) / 4u];
} sPieces;

static void flush_pieces() noexcept {
  auto& b = sPieces;
  const bool open = b.open;
  b.open = false;
  if (!open) return;
  auto* draw = gfx::last_gx_draw(false);
  g_gxState.dirty |= DirtyUniformMtx; // the uniform block still holds the first piece's matrices
  if (draw != b.draw) {
    b.draw = nullptr;
    if (++sPieces186[5] <= 8) Log.error("piece draw lost: {} pieces", b.count);
    return;
  }
  b.draw = nullptr;
  const gfx::Range rec = gfx::push_storage_packed(reinterpret_cast<const u8*>(b.records), size_t(b.count) * sizeof(b.records[0]));
  const u32 entries = (b.vertices + 3u) / 4u;
  for (u32 i = 0; i < b.count; ++i) {
    const u32 end = i + 1u < b.count ? b.records[i + 1u].w[rlnx::pieces::kFirst] / 4u : entries;
    const u32 at = rec.offset / 4u + i * rlnx::pieces::kWords;
    for (u32 e = b.records[i].w[rlnx::pieces::kFirst] / 4u; e < end; ++e) b.table[e] = at;
  }
  const gfx::Range tbl = gfx::push_storage_packed(reinterpret_cast<const u8*>(b.table), size_t(entries) * 4u);
  if (rec.size != b.count * sizeof(b.records[0]) || tbl.size != entries * 4u) { // room was checked for every piece
    draw->instanceCount = 0;
    ++sPieces186[4];
    gfx::note_dropped_draw();
    return;
  }
  draw->immediateData.tileRecords = tbl.offset / 4u;
  ++sPieces186[0];
  sPieces186[1] += b.count;
}

void flush_mtx_batch() noexcept {
  if (sPieces.open) flush_pieces(); // RL-NX (Stage186)
  if (!sMtxBatch.active) return;
  auto* draw = gfx::get_last_draw_command<DrawData>();
#if defined(RL_NX_PCTEST) // RL-NX (Stage175): a batch lost here leaves every tile on the first tile's matrix
  if (draw != sMtxBatch.draw) {
    static uint64_t lost = 0;
    if (++lost <= 40) Log.warn("matrix batch LOST: frame {} words {} (#{})", gfx::current_frame(), sMtxBatch.wordCount, lost);
  }
#endif
  if (draw == sMtxBatch.draw && sMtxBatch.wordCount > 1) {
    const u32 entries = sMtxBatch.wordCount - 1u; // RL-NX (Stage172): the shader bounds its lookup with this count
    sMtxBatch.words[0] = sMtxBatch.slot | (entries << 8);
    if (entries != draw->vtxCount >> 2 && ++sBatch172[0] <= 8)
      Log.warn("matrix table: {} entries for {} vertices", entries, draw->vtxCount);
    const gfx::Range tbl = gfx::push_storage_packed(
        reinterpret_cast<const u8*>(sMtxBatch.words),
        size_t(sMtxBatch.wordCount) * sizeof(u32));
    if (tbl.size == size_t(sMtxBatch.wordCount) * sizeof(u32)) {
      const u32 batchWordOff = tbl.offset / 4u;
      std::memcpy(sMtxBatch.header224 + 220, &batchWordOff, sizeof(u32));
      const gfx::Range u = gfx::push_uniform(sMtxBatch.header224, sizeof(sMtxBatch.header224));
      if (u.size == sizeof(sMtxBatch.header224)) {
        draw->uniformRange.offset = u.offset;
        sMtxBatch.flushedUniform = u.offset;
        ++sBatch156[1];
      }
    }
  }
  sMtxBatch.active = false;
  sMtxBatch.draw = nullptr;
  sMtxBatch.wordCount = 0;
  // RL-NX (Stage156f): Prevent draw_prim / replay_compiled_mesh from merging extra vertices into
  // a flushed sMtxBatch draw (whose abuf table is fixed-size, avoiding GPU page fault) and ensure
  // the next push_gx_draw rebuilds its uniform with the updated matrix pool state.
  g_gxState.dirty |= DirtyUniformMtx;
}
#endif

// RL-NX (Stage173): split out of push_gx_draw. The cached draw's textures after a texture change; asks for new uniforms when a
// size the shader reads changed.
static void refresh_bindings(u8 usedTexMask, u64 curBindGen) noexcept {
  auto& state = g_gxState;
  auto& cache = sDrawCache;
  const auto prevBindGroup = cache.bindGroups.textureBindGroup;
#ifdef AURORA_GFX_DEKO3D
  const u32 prevDirectTexId = cache.bindGroups.directTexSetId;
#endif
  const u8 texRefreshMask = (cache.bindGeneration == curBindGen)
                                ? static_cast<u8>(state.dirtyTexMask & usedTexMask)
                                : usedTexMask;
  resolve_sampled_textures(cache.shaderInfo, texRefreshMask);
  cache.bindGroups = build_bind_groups(cache.shaderInfo, texRefreshMask);
  cache.bindGeneration = texture::current_bind_generation();
  state.dirtyTexMask &= static_cast<u8>(~usedTexMask);
  if (state.dirtyTexMask == 0) {
    state.dirty &= ~DirtyTextures;
  }
  // RL-NX (Stage125/133): Only dirty uniform on texture swap if texture_size_bias inputs actually changed.
  static u64 sLastTexSizeBiasKey = 0;
  static bool sHasTexSizeBiasKey = false;
  const bool bindChanged = (cache.bindGroups.textureBindGroup != prevBindGroup)
#ifdef AURORA_GFX_DEKO3D
                           || (cache.bindGroups.directTexSetId != prevDirectTexId)
#endif
      ;
  if (bindChanged) {
    const unsigned sm = static_cast<unsigned>(cache.shaderInfo.sampledTextures.to_ulong());
    u64 key = sm;
    for (unsigned m = sm; m != 0; m &= m - 1u) {
      const u32 i = static_cast<u32>(__builtin_ctz(m));
      const auto& t = state.textures[i];
      const u32 wh = (u32(t.texObj.width()) << 16) | u32(t.texObj.height());
      const u32 lb = t.texObj.mode0 & 0x0001FE00u; // lod_bias bits in mode0
      const auto* tr = t.get_ref();
      const u32 rep = (tr && tr->hasArbitraryMips) ? (tr->size.width | 0x80000000u) : 0u;
      key = rlnx::gxprep::mix(key, (u64(wh) << 32) | u64(lb ^ rep));
    }
    if (!sHasTexSizeBiasKey || key != sLastTexSizeBiasKey) {
      sLastTexSizeBiasKey = key;
      sHasTexSizeBiasKey = true;
      state.dirty |= DirtyUniform;
    }
  }
}

// RL-NX (Stage175): the key of the current material. Every valid state fits; false only for impossible counts.
static bool material_key(MaterialKey& k, const GXState& s, GXVtxFmt fmt, u8 lineMode, bool tiles, u64 targetLayoutKey) noexcept {
  // Registers never written keep defaults that differ from a written 0. Which ones those are settles during start-up; the
  // bits other registers reset on the side (BP 0, CP 30, XF 9/18/20-26/3F) are not used below.
  struct Seen { u64 v[10]; };
  static Seen seen{};
  static u32 seenGen = 0;
  static_assert(sizeof(s.bpRegValid) == 32 && sizeof(s.cpRegValid) == 32 && sizeof(s.xfRegValid) <= 16);
  Seen now{};
  std::memcpy(&now.v[0], &s.bpRegValid, 32);
  std::memcpy(&now.v[4], &s.cpRegValid, 32);
  std::memcpy(&now.v[8], &s.xfRegValid, sizeof(s.xfRegValid));
  now.v[0] |= 1u;
  now.v[4] |= u64(1) << 0x30;
  now.v[8] |= (u64(1) << 0x09) | (u64(1) << 0x18) | (u64(1) << 0x3F) | (u64(0x7F) << 0x20);
  if (std::memcmp(&now, &seen, sizeof now) != 0) {
    seen = now;
    ++seenGen;
  }
  const u32 stages = s.numTevStages, gens = s.numTexGens;
  if (stages > MaxTevStages || gens > MaxTexCoord || 46u + gens * 5u + stages * 3u + (stages + 1u) / 2u > MaterialKey::kMax) return false;
  const auto bits = [](float f) { return std::bit_cast<u32>(f); };
  k.n = 0;
  k.put(stages | (gens << 8) | (u32(s.numIndStages) << 16) | (u32(s.cullMode) << 24) | (u32(s.zFreeze) << 28) | (u32(tiles) << 29) |
        (u32(s.drawsBlocking) << 30));
  k.put(u32(fmt) | (u32(lineMode) << 8) | (u32(s.fog.rangeEnabled) << 16) | (u32(s.fog.type) << 20) | (u32(g_uberMode) << 28));
  k.put(seenGen);
  k.put(gfx::pipeline_epoch());
  k.put(static_cast<u32>(targetLayoutKey));
  k.put(static_cast<u32>(targetLayoutKey >> 32));
  for (const u32 r : {0x40u, 0x41u, 0x42u, 0x43u, 0xF3u}) k.put(s.bpRegCache[r]);
  std::memcpy(k.w + k.n, &s.bpRegCache[0xF6], 32); // konst selectors and swap tables
  k.n += 8;
  k.put(s.cpRegCache[0x50]);
  k.put(s.cpRegCache[0x60]);
  for (const u32 r : {0x70u, 0x80u, 0x90u}) k.put(s.cpRegCache[r + fmt]);
  k.put(bits(s.frontOffset));
  k.put(bits(s.frontScale));
  k.put(bits(s.backOffset));
  k.put(bits(s.backScale));
  k.put(bits(s.clamp));
  for (u32 r = 0x0E; r <= 0x11; ++r) {
    const u32 v = s.xfRegCache[r];
    k.put((v & 2u) ? v & ~0x783Cu : v & 1u); // the light mask is uniform data; an unlit channel uses only its source
  }
  if (s.numIndStages) {
    k.put(s.bpRegCache[0x25]);
    k.put(s.bpRegCache[0x26]);
    k.put(s.bpRegCache[0x27]);
  }
  u32 pair = 0, half = 0;
  for (u32 m = indexed_attr_mask(s); m != 0; m &= m - 1u) { // at most 12: which ones follows from CP 50/60
    const auto& a = s.arrays[GX_VA_POS + __builtin_ctz(m)];
    pair |= (u32(static_cast<u8>(a.stride)) | (u32(a.le) << 8)) << half;
    if (half) k.put(pair), pair = half = 0;
    else half = 16;
  }
  if (half) k.put(pair);
  static_assert(sizeof(TcgConfig) == 20);
  std::memcpy(k.w + k.n, s.tcgs.data(), gens * sizeof(TcgConfig));
  k.n += gens * 5u;
  std::memcpy(k.w + k.n, &s.bpRegCache[0xC0], stages * 8u);
  k.n += stages * 2u;
  std::memcpy(k.w + k.n, &s.bpRegCache[0x10], stages * 4u);
  k.n += stages;
  std::memcpy(k.w + k.n, &s.bpRegCache[0x28], (stages + 1u) / 2u * 4u);
  k.n += (stages + 1u) / 2u;
  if (k.n & 1u) k.put(0);
  return true;
}
static u32 material_hash(const MaterialKey& k) noexcept {
  u64 h = k.n;
  for (u32 i = 0; i < k.n; i += 2) {
    u64 v;
    std::memcpy(&v, k.w + i, 8);
    h = (h ^ v) * 0x9E3779B97F4A7C15ull;
    h ^= h >> 31; // the set comes from the low bits, which a product alone hardly mixes
  }
  return static_cast<u32>(h ^ (h >> 32));
}

#if defined(RL_NX_PCTEST)
// RL-NX (Stage186): R2_DRAW_DUMP=<first frame>:<every>:<frames>: one line per draw with hashes of each group of state, to see what
// keeps neighbouring draws apart. For reading only: nothing is decided from these hashes.
static void dump_draw186(char kind, uint64_t serial, GXVtxFmt fmt, u32 vertices) noexcept {
  static const std::array<u32, 3> when = [] {
    std::array<u32, 3> w{0, 0, 0};
    if (const char* e = std::getenv("R2_DRAW_DUMP")) std::sscanf(e, "%u:%u:%u", &w[0], &w[1], &w[2]);
    return w;
  }();
  if (!when[2]) return;
  const u32 frame = gfx::current_frame();
  if (frame < when[0] || (frame - when[0]) % when[1] || (frame - when[0]) / when[1] >= when[2]) return;
  const auto h = [](const void* p, size_t n, u32 seed = 2166136261u) {
    const auto* b = static_cast<const u8*>(p);
    for (size_t i = 0; i < n; ++i) seed = (seed ^ b[i]) * 16777619u;
    return seed;
  };
  const auto& s = g_gxState;
  MaterialKey key;
  const bool keyed = material_key(key, s, fmt, 0, false, gfx::get_render_target_layout_key());
  u32 tex = 2166136261u, arr = 2166136261u;
  for (u32 i = 0; i < s.numTevStages; ++i) {
    const u32 m = u32(s.tevStages[i].texMapId);
    if (m < MaxTextures) tex = h(&s.loadedTextures[m].data, sizeof(void*), tex);
  }
  for (u32 m = indexed_attr_mask(s); m != 0; m &= m - 1u) arr = h(&s.arrays[GX_VA_POS + __builtin_ctz(m)].data, sizeof(void*), arr);
  Log.info("D186 {} {} {} v={} dirty={:02X} mat={:08X} tex={:08X} arr={:08X} cur={} pn={:08X} pnall={:08X} tm={:08X} pt={:08X} reg={:08X} k={:08X} chan={:08X} light={:08X} fog={:08X} blend={} zw={} pnidx={}",
           frame, kind, serial, vertices, u32(s.dirty), keyed ? material_hash(key) : 0u, tex, arr, s.currentPnMtx,
           h(&s.pnMtx[std::min<u32>(s.currentPnMtx, MaxPnMtx - 1)], sizeof(PnMtx)), h(s.pnMtx.data(), sizeof(s.pnMtx)),
           h(s.texMtxs.data(), sizeof(s.texMtxs)), h(s.ptTexMtxs.data(), sizeof(s.ptTexMtxs)), h(s.colorRegs.data(), sizeof(s.colorRegs)),
           h(s.kcolors.data(), sizeof(s.kcolors)), h(s.colorChannelState.data(), sizeof(s.colorChannelState)),
           h(s.lights.data(), sizeof(s.lights)), h(&s.fog, sizeof(s.fog)), int(s.blendMode), int(s.depthUpdate),
           int(s.vtxDesc[GX_VA_PNMTXIDX]));
}
#endif

// RL-NX (Stage173): tileRecords != 0 draws terrain tiles. Returns false, with nothing drawn, when their shader is not built
// yet: the caller then draws the strips, which the ubershader can do.
static bool push_gx_draw(GXPrimitive prim, GXVtxFmt fmt, u16 vtxCount, gfx::Range vertRange, gfx::Range idxRange,
                         u32 numIndices, u32 tileRecords = 0) noexcept {
#ifdef __SWITCH__
  flush_mtx_batch(); // RL-NX (Stage156): finalize any open multi-tile batch before pushing a new draw.
  sPieces.draw = nullptr; // RL-NX (Stage186)
#endif
  auto& state = g_gxState;
  auto& cache = sDrawCache;

  // GX_CULL_ALL discards every polygon (lines and points are not culled); WebGPU has no
  // equivalent cull mode, so such draws are simply not issued.
  if (state.cullMode == GX_CULL_ALL && line_mode_for_prim(prim) == 0) {
    return true;
  }


#ifdef __SWITCH__
  const auto begin145=s145::start<s145::Draws>();
#endif
  DrawImmediateData immediates{.vtxStart = vertRange.offset, .currentPnMtx = state.currentPnMtx, .tileRecords = tileRecords};
  for (u32 m = indexed_attr_mask(state); m != 0; m &= m - 1u) {
    const int attr = GX_VA_POS + __builtin_ctz(m);
    auto& array = state.arrays[attr];
    if (array.cachedRange.size == 0) {
      array.cachedRange = push_storage_dedup(array.data, array.size); // RL-NX (Stage121): per-frame array dedup.
    }
    immediates.arrayStart[attr - GX_VA_POS] = array.cachedRange.offset;
  }

  const u8 lineMode = line_mode_for_prim(prim);
  // RL-NX (Stage90): Route immediate draws through NativeSceneRuntime (transient frame-ring
  // geometry + O(1) MRU material cache + zero-copy 5-block component dedup + parallel writes).
  if (rlnxNativeSceneActive()) {
    if (auto* sceneRt = scene::NativeSceneRuntime::ensure_active()) {
      uint32_t instCount = 1;
      if (prim == GX_LINES) instCount = vtxCount / 2;
      else if (prim == GX_LINESTRIP) instCount = vtxCount - 1;
      else if (prim == GX_POINTS) instCount = vtxCount;
      if (sceneRt->try_submit_immediate_draw(prim, fmt, vtxCount, vertRange, idxRange,
                                             numIndices, instCount, immediates, state)) {
        cache.hasPipeline = false;
        cache.uniformRange = {};
        cache.lastDrawFmt = fmt;
        cache.lineMode = lineMode;
        cache.zFreezePlaneGen = state.zFreezePlaneGen;
        cache.nbtCacheGen = state.nbtCacheGen;
        state.dirty = 0;
        state.dirtyTexMask = 0; // RL-NX (Stage152): keep dirtyTexMask coherent with state.dirty.
        return true;
      }
    }
  }

#ifdef __SWITCH__
  const auto pipe145=begin145 ? s136::tick() : 0;
#endif
  const auto targetLayoutKey = gfx::get_render_target_layout_key(); // RL-NX (Stage122): zero-copy cached key.
  const bool pipelineValid = cache.hasPipeline && (state.dirty & DirtyPipeline) == 0 && cache.fmt == fmt &&
                             cache.lineMode == lineMode && cache.targetLayoutKey == targetLayoutKey &&
                             cache.tiles == (tileRecords != 0); // RL-NX (Stage173)
  if (!pipelineValid) {
    const bool hadPipeline = cache.hasPipeline;
    // RL-NX (Stage165): Save compact comparison fields and populate cache.config in-place
    // (eliminates 2.2 KB MaterialPlan stack zero-init + 2.2 KB copy on every pipeline state change).
    const u32 prevUniformSize = cache.shaderInfo.uniformSize;
    const u64 prevLayoutBits = cache.shaderInfo.uniformLayoutBits;
    const auto prevSampledTex = cache.shaderInfo.sampledTextures;
    const auto prevSampledIndTex = cache.shaderInfo.sampledIndTextures;
    const auto prevUsesPTTexMtx = cache.shaderInfo.usesPTTexMtx;
    const auto prevUsedIndTexMtxs = cache.shaderInfo.usedIndTexMtxs;
    const bool prevUsesFog = cache.shaderInfo.usesFog;
    const bool prevLighting = cache.shaderInfo.lightingEnabled;
    const u8 prevLineMode = cache.shaderInfo.lineMode;
    const bool prevZFreeze = cache.shaderInfo.zFreeze;
    const bool prevNbtCache = cache.shaderInfo.nbtCache;
    ++sTotals175[0];
    // RL-NX (Stage175)
    MaterialKey key175;
    const bool keyed175 = sMaterialsOn && material_key(key175, state, fmt, lineMode, tileRecords != 0, targetLayoutKey);
    MaterialSlot* slot175 = nullptr;
    bool known175 = false;
    if (keyed175) {
      const u32 hash = material_hash(key175), set = hash & (kMaterialSets - 1u);
      auto& tag = sMaterialTags[set];
      for (u32 w = 0; w < 2 && !known175; ++w) {
        if (tag.hash[w] != hash) continue;
        slot175 = &sMaterials[set][w];
        known175 = slot175->key.n == key175.n && !std::memcmp(slot175->key.w, key175.w, key175.n * 4u);
        if (known175) sMaterialOld[set] = static_cast<u8>(w ^ 1u);
      }
      if (!known175) { // filled in below, once the description is built
        const u32 w = sMaterialOld[set];
        slot175 = &sMaterials[set][w];
        slot175->key.n = 0; // never matches until it is complete
        slot175->piece = 0; // RL-NX (Stage186)
        tag.hash[w] = hash;
        sMaterialOld[set] = static_cast<u8>(w ^ 1u);
      }
    }
    if (known175) {
      ++sTotals175[1];
      cache.shaderInfo = slot175->info;
      cache.configValid = false;
      if (sMaterialsVerify) [[unlikely]] {
        PipelineConfig fresh;
        populate_pipeline_config(fresh, state, prim, fmt);
        fresh.shaderConfig.tiles = tileRecords != 0;
        if (gfx::pipeline_ref(fresh) != slot175->pipelineRef && ++sTotals175[3] <= 20)
          Log.error("R2_STATE_VERIFY: a remembered material is not the current one ({} words)", key175.n);
      }
    } else {
    populate_pipeline_config(cache.config, state, prim, fmt);
    cache.config.shaderConfig.tiles = tileRecords != 0; // RL-NX (Stage173)
    cache.configValid = true;
    cache.shaderInfo = build_shader_info(cache.config.shaderConfig);
    }
    sMaterialNow = slot175; // RL-NX (Stage186)
    cache.tiles = tileRecords != 0;
    // RL-NX (Stage173): the tile shader needs the matrix pool; without it no such shader may be requested.
    if (tileRecords && !cache.shaderInfo.mtxPool) {
      cache.hasPipeline = false;
      cache.uniformRange = {};
      state.dirty |= DirtyPipeline | DirtyUniform;
      return false;
    }
    // RL-NX (Stage125/165): Only dirty uniform block when shader-uniform layout actually changed.
    const bool sameUniformLayout =
        hadPipeline && prevUniformSize == cache.shaderInfo.uniformSize &&
        prevLayoutBits == cache.shaderInfo.uniformLayoutBits &&
        prevUsesPTTexMtx == cache.shaderInfo.usesPTTexMtx &&
        prevUsedIndTexMtxs == cache.shaderInfo.usedIndTexMtxs &&
        prevUsesFog == cache.shaderInfo.usesFog &&
        prevLighting == cache.shaderInfo.lightingEnabled &&
        prevLineMode == cache.shaderInfo.lineMode &&
        prevZFreeze == cache.shaderInfo.zFreeze &&
        prevNbtCache == cache.shaderInfo.nbtCache;
    if (!hadPipeline || prevSampledTex != cache.shaderInfo.sampledTextures ||
        prevSampledIndTex != cache.shaderInfo.sampledIndTextures) {
      cache.bindGeneration = 0;
    }
#ifndef NDEBUG
    if (cache.configValid) validate_shader_config(cache.config.shaderConfig, cache.shaderInfo, g_gxState.numTexGens);
#endif
    if (known175) { // RL-NX (Stage175)
      cache.pipelineRef = slot175->pipelineRef;
      cache.uberRef = slot175->uberRef;
    } else {
    // RL-NX (Stage163): Reverted Stage162 148 KB sPipeMru (thrashed A57 L1D/L2 on Hoth, +7.5% on 145_pipeline).
    cache.pipelineRef = gfx::pipeline_ref(cache.config);
    // RL-NX (Stage124): Cache uberRef by fixed-function key + targetLayoutKey to skip 2.2 KB uber_pipeline_config + XXH3.
    if (g_uberMode != UberMode::Off) {
      struct UberKey {
        u64 layoutKey = 0;
        u32 depthFunc = 0, cullMode = 0, blendMode = 0, blendFacSrc = 0, blendFacDst = 0, blendOp = 0, dstAlpha = 0;
        u32 poBits = 0, poScaleBits = 0, poClampBits = 0;
        u8 flags = 0; // depthCompare|depthUpdate|alphaUpdate|colorUpdate|lineMode|zFreeze
        bool operator==(const UberKey&) const = default;
      };
      struct UberSlot {
        UberKey key{};
        gfx::PipelineRef ref{};
        bool valid = false;
      };
      constexpr size_t kUberSlots = 64;
      static UberSlot sUberCache[kUberSlots]{};
      const auto& c = cache.config;
      const UberKey uk{
          targetLayoutKey,
          u32(c.depthFunc), u32(c.cullMode), u32(c.blendMode), u32(c.blendFacSrc), u32(c.blendFacDst), u32(c.blendOp),
          c.dstAlpha, c.polygonOffsetBits, c.polygonOffsetScaleBits, c.polygonOffsetClampBits,
          u8((c.depthCompare ? 1u : 0u) | (c.depthUpdate ? 2u : 0u) | (c.alphaUpdate ? 4u : 0u) |
             (c.colorUpdate ? 8u : 0u) | (u32(c.shaderConfig.lineMode) << 4) | (c.shaderConfig.zFreeze ? 64u : 0u)),
      };
      u64 uh = uk.layoutKey ^ (u64(uk.depthFunc) << 1) ^ (u64(uk.cullMode) << 5) ^ (u64(uk.blendMode) << 9) ^
               (u64(uk.blendFacSrc) << 13) ^ (u64(uk.blendFacDst) << 17) ^ (u64(uk.flags) << 25) ^ uk.poBits;
      uh ^= uh >> 17;
      auto& us = sUberCache[uh & (kUberSlots - 1)];
      if (us.valid && us.key == uk) [[likely]] {
        cache.uberRef = us.ref;
      } else {
        cache.uberRef = gfx::find_pipeline(uber_pipeline_config(cache.config), gfx::get_render_target_layout());
        us.key = uk;
        us.ref = cache.uberRef;
        us.valid = true;
      }
    } else {
      cache.uberRef = {};
    }
    if (slot175) {
      slot175->key.n = key175.n;
      std::memcpy(slot175->key.w, key175.w, key175.n * 4u);
      slot175->info = cache.shaderInfo;
      slot175->pipelineRef = cache.pipelineRef;
      slot175->uberRef = cache.uberRef;
    }
    }
    cache.specializedReady = false;
    cache.targetLayoutKey = targetLayoutKey;
    cache.fmt = fmt;
    cache.lineMode = lineMode;
    cache.hasPipeline = true;
    state.dirty = (state.dirty & ~DirtyPipeline) | (sameUniformLayout ? 0 : DirtyUniform);
  }


#ifdef __SWITCH__
  const auto bind145=begin145 ? s136::tick() : 0;
#endif
  // RL-NX (Stage152/155): Per-slot dirtyTexMask skips resolve_sampled_textures + build_bind_groups when
  // only texture slots unused by the current shader were modified, and restricts refresh to dirty slots.
  const u8 usedTexMask = static_cast<u8>(cache.shaderInfo.sampledTextures.to_ulong() |
                                         cache.shaderInfo.sampledIndTextures.to_ulong());
  const u64 curBindGen = texture::current_bind_generation();
  const bool bindGroupsValid =
      ((state.dirty & DirtyTextures) == 0 || (state.dirtyTexMask & usedTexMask) == 0) &&
      cache.bindGeneration == curBindGen;
  if (!bindGroupsValid) {
    refresh_bindings(usedTexMask, curBindGen); // RL-NX (Stage173): split out, tile draws use it too
  }


#ifdef __SWITCH__
  const auto uniform145=begin145 ? s136::tick() : 0;
#endif
  // Hybrid ubershaders: until the specialized pipeline is built, the draw uses the ubershader
  // (its own uniform block) rather than being skipped.
  bool useUber = false;
  if (g_uberMode == UberMode::Exclusive) {
    useUber = true;
  } else if (g_uberMode == UberMode::Hybrid) {
    if (!cache.specializedReady) {
      cache.specializedReady = gfx::pipeline_ready(cache.pipelineRef);
    }
    useUber = !cache.specializedReady && gfx::pipeline_ready(cache.uberRef);
  }
  // RL-NX (Stage173): only the specialized shader reads tile records.
  if (tileRecords && (useUber || (g_uberMode == UberMode::Hybrid && !cache.specializedReady))) return false;
  if (useUber != cache.uniformUber) {
    state.dirty |= DirtyUniform;
  }
  if (useUber && !cache.configValid) { // RL-NX (Stage175): only this path still reads the description
    populate_pipeline_config(cache.config, state, prim, fmt);
    cache.config.shaderConfig.tiles = tileRecords != 0;
    cache.configValid = true;
  }
  if (useUber) {
    std::atomic_ref{gfx::detail::resources().stats.uberDraws}.fetch_add(1, std::memory_order_relaxed);
  }

  const bool uniformValid = (state.dirty & (DirtyUniform | DirtyUniformMtx)) == 0 && cache.uniformRange.size != 0; // RL-NX (Stage154)
#ifdef __SWITCH__
  s136::add(s136::UniformCalls);
  if (uniformValid) s136::add(s136::UniformSame);
#endif
  if (!uniformValid) {
    ++sTotals175[2];
    const bool mtxOnly = (state.dirty & DirtyUniform) == 0 && (state.dirty & DirtyUniformMtx) != 0 && !useUber; // RL-NX (Stage154)
    cache.materialOffset = UINT32_MAX;
    cache.uniformRange = useUber ? build_uber_uniform(cache.config.shaderConfig, cache.shaderInfo)
                                 : build_uniform(cache.shaderInfo, cache.materialOffset, mtxOnly);
    cache.uniformUber = useUber;
    cache.zFreezePlaneGen = state.zFreezePlaneGen;
    cache.nbtCacheGen = state.nbtCacheGen;
    state.dirty &= ~(DirtyUniform | DirtyUniformMtx); // RL-NX (Stage154)
  }
  if (state.fog.rangeEnabled) { // RL-NX (Stage175): as the description, which a change of this flag rebuilds
    const auto key = fog_range_lut_key();
    if (!cache.hasFogRange || cache.fogRangeKey != key) {
      cache.fogRange = push_fog_range_lut(key);
      cache.fogRangeKey = key;
      cache.hasFogRange = true;
    }
  }
  immediates.fogRangeBase = cache.fogRange.offset / sizeof(u32);


#ifdef __SWITCH__
  const auto cmd145=begin145 ? s136::tick() : 0;
#endif
  state.dirty &= ~DirtyImmediates;

  uint32_t instanceCount = 1;
  if (prim == GX_LINES) {
    instanceCount = vtxCount / 2;
  } else if (prim == GX_LINESTRIP) {
    instanceCount = vtxCount - 1;
  } else if (prim == GX_POINTS) {
    instanceCount = vtxCount;
  }
  cache.lastDrawFmt = fmt;
  gfx::push_draw_command(DrawData{
      .pipeline = useUber ? cache.uberRef : cache.pipelineRef,
      .bindGroups = cache.bindGroups,
      .vertRange = vertRange,
      .idxRange = idxRange,
      .uniformRange = {cache.uniformRange.offset, cache.materialOffset == UINT32_MAX ? cache.uniformRange.offset : cache.materialOffset},
      .immediateData = immediates,
      .vtxCount = vtxCount,
      .indexCount = numIndices,
      .instanceCount = instanceCount,
      .dstAlpha = state.dstAlpha,
  });
#ifdef __SWITCH__
  if (begin145) {
    const auto end=s136::tick();
    s145::add(s145::Draws,1);
    s145::add(s145::Arrays,pipe145-begin145);
    s145::add(s145::Pipeline,bind145-pipe145);
    s145::add(s145::Textures,uniform145-bind145);
    s145::add(s145::Uniform,cmd145-uniform145);
    s145::add(s145::Command,end-cmd145);
  }
#endif
  return true;
}

static void handle_draw_unmerged(GXPrimitive prim, GXVtxFmt fmt, u16 vtxCount, gfx::Range vertRange) noexcept {
  ZoneScoped;
  u32 numIndices = 0;
  gfx::Range idxRange;

  if (prim != GX_TRIANGLES) {
    ZoneScopedN("build idx buffer");
    // RL-NX (Stage107): Always write indices directly into GPU staging buffer (zero intermediate idxBuf copy).
    const u32 cnt = calc_idx_count(prim, vtxCount);
    if (cnt > 0) {
      if (auto* raw = gfx::reserve_indices(size_t(cnt) * sizeof(u16), 4, idxRange)) {
        numIndices = write_idx_direct(reinterpret_cast<u16*>(raw), prim, 0, vtxCount);
      }
    }
  }

  push_gx_draw(prim, fmt, vtxCount, vertRange, idxRange, numIndices);
}

// Truncate vertex count to a valid number for the given primitive type
static constexpr u16 trunc_vtx_count(GXPrimitive prim, u16 vtxCount) noexcept {
  switch (prim) {
  case GX_QUADS:
    return vtxCount & ~3;
  case GX_TRIANGLES:
    return vtxCount - vtxCount % 3;
  case GX_TRIANGLESTRIP:
  case GX_TRIANGLEFAN:
    return vtxCount < 3 ? 0 : vtxCount;
  case GX_LINES:
    return vtxCount & ~1;
  case GX_LINESTRIP:
    return vtxCount < 2 ? 0 : vtxCount;
  default:
    return vtxCount;
  }
}

// RL-NX (Stage152b): Allow draw merging when only unused texture slots are dirty in dirtyTexMask.
template <typename CacheT>
static inline bool state_clean_for_cached_draw(const GXState& s, const CacheT& c) noexcept {
  if ((s.dirty & ~DirtyTextures) != 0) return false;
  if ((s.dirty & DirtyTextures) == 0) return true;
  const u8 used = static_cast<u8>(c.shaderInfo.sampledTextures.to_ulong() |
                                  c.shaderInfo.sampledIndTextures.to_ulong());
  return (s.dirtyTexMask & used) == 0;
}

template<bool Grid141>
static void draw_prim(GXPrimitive prim, GXVtxFmt fmt, u16 vtxCount, ByteReader& reader,
                      const rlnx::gxprep::InputPlan* inputPlan) noexcept {
  if constexpr (Grid141) {
    prim=GX_TRIANGLESTRIP;
    fmt=static_cast<GXVtxFmt>(0);
    inputPlan=nullptr;
  }
  // RL-NX: Stage69 scoped immutable input state; early returns restore legacy decoding.
  struct InputScope {const rlnx::gxprep::InputPlan* previous;GXVtxFmt previousFmt;
    ~InputScope(){sActiveInputPlan=previous;sActiveInputFmt=previousFmt;}} inputScope{sActiveInputPlan,sActiveInputFmt};
  sActiveInputPlan=inputPlan;sActiveInputFmt=fmt;
  ZoneScoped;
  u32 vtxSize;
  if(inputPlan)vtxSize=inputPlan->stride; // RL-NX: Stage69 bridge already decoded this format.
  else if (g_gxState.lastVtxFmt == fmt)
    LIKELY { vtxSize = g_gxState.lastVtxSize; }
  else
    UNLIKELY { vtxSize = calc_vtx_size(fmt); }

  u32 totalVtxBytes = vtxCount * vtxSize;
  if (totalVtxBytes > reader.remaining())
    UNLIKELY { handle_draw_overrun(totalVtxBytes, reader); }
  // RL-NX: Consume the full encoded payload exactly once, even when the draw is shortened or dropped.
  const auto vertexData = reader.take(totalVtxBytes);

  vtxCount = trunc_vtx_count(prim, vtxCount);
  if (vtxCount == 0)
    UNLIKELY { return; }

  // Too few vertices for a single primitive: hardware draws nothing. Consume the data and drop
  // the draw, so it cannot become part of a merged batch either.
  // (A quad needs three: see prepare_idx_buffer.)
  const u16 minVerts = (prim == GX_LINES || prim == GX_LINESTRIP) ? 2
                       : prim == GX_POINTS ? 1
                                           : 3;
  if (vtxCount < minVerts) {
    // RL-NX: The payload above already advanced to the next command.
    return;
  }

  const u8* verts = vertexData.data(); // RL-NX: Inspect this draw, not the following command.
  // A draw with nothing changed since the previous one (glyphs of a text, pieces of an element)
  // keeps its widescreen scales: no per-draw work, and an element moves as one.
  // (Screen-position sprites each have their own center, draws filling the screen their own
  // extent: always.)
  const bool unchanged = state_clean_for_cached_draw(g_gxState, sDrawCache) && fmt == sDrawCache.lastDrawFmt && !g_gxState.fillScreen &&
                         !is_screen_sprite(static_cast<GXPrimitive>(prim), vtxCount);
  if (!unchanged) {
    // RL-NX (Stage165): Cache 3D perspective widescreen_scale() by (projGen, viewport, k, v, hudAnchoring)
    // since 3D draws don't depend on vertices and make up ~99% of Hoth draws.
    static u64 sWs3dProjGen = UINT64_MAX;
    static float sWs3dLvp[4]{}, sWs3dRvp[4]{};
    static float sWs3dK = -1.f, sWs3dV = -1.f;
    static bool sWs3dHudAnchor = false;
    static ProjScale sWs3dScale{};
    ProjScale ps{};
    const bool canCache3d = (g_gxState.projType != GX_ORTHOGRAPHIC) && !g_gxState.fillScreen;
    if (canCache3d) [[likely]] {
      const float k = widescreen_factor();
      const float v = (k == 1.f) ? 1.f : letterbox_factor();
      const bool hudAnchor = g_gxState.hudAnchoring;
      const auto& lv = g_gxState.logicalViewport;
      const auto& rv = g_gxState.renderViewport;
      if (sWs3dProjGen == g_gxState.projGen && sWs3dK == k && sWs3dV == v && sWs3dHudAnchor == hudAnchor &&
          sWs3dLvp[0] == lv.left && sWs3dLvp[1] == lv.top && sWs3dLvp[2] == lv.width && sWs3dLvp[3] == lv.height &&
          sWs3dRvp[0] == rv.left && sWs3dRvp[1] == rv.top && sWs3dRvp[2] == rv.width && sWs3dRvp[3] == rv.height) [[likely]] {
        ps = sWs3dScale;
      } else {
        ps = widescreen_scale(fmt, verts, vtxCount, vtxSize, static_cast<GXPrimitive>(prim));
        sWs3dProjGen = g_gxState.projGen;
        sWs3dK = k;
        sWs3dV = v;
        sWs3dHudAnchor = hudAnchor;
        sWs3dLvp[0] = lv.left; sWs3dLvp[1] = lv.top; sWs3dLvp[2] = lv.width; sWs3dLvp[3] = lv.height;
        sWs3dRvp[0] = rv.left; sWs3dRvp[1] = rv.top; sWs3dRvp[2] = rv.width; sWs3dRvp[3] = rv.height;
        sWs3dScale = ps;
      }
    } else {
      ps = widescreen_scale(fmt, verts, vtxCount, vtxSize, static_cast<GXPrimitive>(prim));
      if (g_gxState.fillScreen) {
        ps = fill_screen_scale(ps, fmt, verts, vtxCount, vtxSize);
      }
    }
    if (ps.x != g_gxState.projXScale || ps.y != g_gxState.projYScale || ps.xOffset != g_gxState.projXOffsetScale ||
        ps.xAdd != g_gxState.projXAdd || ps.yAdd != g_gxState.projYAdd) {
      g_gxState.projXScale = ps.x;
      g_gxState.projYScale = ps.y;
      g_gxState.projXOffsetScale = ps.xOffset;
      g_gxState.projXAdd = ps.xAdd;
      g_gxState.projYAdd = ps.yAdd;
      g_gxState.dirty |= DirtyUniform;
      ++g_gxState.projGen; // RL-NX (Stage129):
      if (canCache3d) sWs3dProjGen = g_gxState.projGen; // RL-NX (Stage165): keep cache coherent with bumped projGen.
    }
  }

  const bool triangles =
      prim == GX_QUADS || prim == GX_TRIANGLES || prim == GX_TRIANGLESTRIP || prim == GX_TRIANGLEFAN;
  if (g_gxState.zFreeze) {
    update_zfreeze_plane();
    if (sDrawCache.zFreezePlaneGen != g_gxState.zFreezePlaneGen) {
      g_gxState.dirty |= DirtyUniform;
    }
    // RL-NX (R2_ZFREEZE_LOG=1): zfreeze is the only place in this pipeline that writes one constant depth
    // across a whole quad - clamp(plane(x, y), 0, 1) at every pixel - and the RL-NX flicker's depth dumps are
    // a single value over the picture's whole rect (9.30). This names the draws that use it and says what the
    // plane evaluates to: a plane that clamps to 1.0 writes far depth across the viewport and every depth-tested
    // draw after it is rejected, while the undepth-tested stars, sprites and HUD still paint - the flicker's
    // recorded picture. Diagnostic only.
      static const bool zfLog = getenv("R2_ZFREEZE_LOG") != nullptr;
      if (zfLog) {
        ++s_zfreezeDraws;
        const auto& vp = g_gxState.renderViewport;
        const auto& plane = g_gxState.zFreezePlane;
        const float pa = plane.m[0], pb = plane.m[1], pc = plane.m[2];
        const float cx = vp.left + vp.width * 0.5f;
        const float cy = vp.top + vp.height * 0.5f;
        const auto at = [&](float x, float y) { return std::clamp(pa * x + pb * y + pc, 0.f, 1.f); };
        if (s_zfreezeLogged < 12 || s_zfreezeDraws % 600 == 0) {
          ++s_zfreezeLogged;
          Log.info("zfreeze draw {}: plane {:.4f} {:.4f} {:.4f}, viewport {}x{} at ({}, {}), gen {}", s_zfreezeDraws,
                   pa, pb, pc, vp.width, vp.height, vp.left, vp.top, g_gxState.zFreezePlaneGen);
          Log.info("  depth at centre ({:.0f}, {:.0f}) {:.4f}, top edge {} bottom edge {:.4f} right edge {} (1.0 = "
                   "far under reversed depth: nothing behind it passes)",
                   cx, cy, at(cx, cy), at(cx, vp.top), at(cx, vp.top + vp.height), at(vp.left + vp.width, cy));
        }
      }
  } else if (triangles && (sRefSuperseded || sZRefSuperseded)) { // RL-NX (Stage167/168)
    ++sTotals168[1];
  } else if (triangles) {
    ++sTotals168[0];
    // before any culling: the reference triangle is often drawn with GX_CULL_ALL
    note_zfreeze_reference(fmt, verts + (vtxCount - 3) * vtxSize, vtxSize);
  }
  // RL-NX (Stage124): Inline fast-reject skips out-of-line note_nbt call on non-NBT draws (>95% of draws).
  if (!sRefSuperseded && g_gxState.vtxDesc[GX_VA_NRM] != GX_NONE && g_gxState.vtxFmts[fmt].attrs[GX_VA_NRM].cnt != GX_NRM_XYZ) [[unlikely]] {
    note_nbt(fmt, verts + (vtxCount - 1) * vtxSize);
  }
  if ((sNbtRaw.pending || sDrawCache.nbtCacheGen != g_gxState.nbtCacheGen) && reads_nbt_cache(fmt)) {
    flush_nbt(); // RL-NX (Stage168)
    if (sDrawCache.nbtCacheGen != g_gxState.nbtCacheGen) g_gxState.dirty |= DirtyUniform;
  }

#ifdef __SWITCH__
  if (sMtxBatch.active) flush_mtx_batch(); // RL-NX (Stage156): keep legacy merges separate from mtx-batched grids.
#endif
#if defined(RL_NX_PCTEST)
  if (!Grid141) dump_draw186('P', prim, fmt, vtxCount); // RL-NX (Stage186)
#endif
  const bool cleanState = state_clean_for_cached_draw(g_gxState, sDrawCache) && fmt == sDrawCache.lastDrawFmt && sDrawCache.lineMode == 0 &&
                          prim != GX_LINES && prim != GX_LINESTRIP && prim != GX_POINTS;
  auto* lastDraw = cleanState ? gfx::get_last_draw_command<DrawData>() : nullptr;
#ifdef __SWITCH__
  if (lastDraw && has_fixed_table(lastDraw)) lastDraw = nullptr; // RL-NX (Stage172)
#endif
  const bool canMergeLegacy = lastDraw != nullptr && lastDraw->instanceCount == 1;
  // RL-NX (Stage90): Preserve consecutive identical-state merging on the native scene immediate tail.
  auto* sceneRt = (cleanState && !canMergeLegacy && rlnxNativeSceneActive()) ? scene::NativeSceneRuntime::get() : nullptr;
  gfx::Range sceneLastVert{};
  auto* sceneTail = sceneRt ? sceneRt->pending_immediate_tail(vtxCount, sceneLastVert) : nullptr;
  const bool canMergeScene = sceneTail != nullptr;
  const bool canMerge = canMergeLegacy || canMergeScene;

  // The frame's buffers are fixed-size: a draw that would overflow one is dropped (and counted)
  // rather than ending the program. Index bound: lines expand to 12 bytes a vertex at most, and
  // a merge may index the previous plain triangle list as well.
  {
    size_t storageNeed = 64 * 1024;
    for (u32 m = indexed_attr_mask(g_gxState); m != 0; m &= m - 1u) {
      const int attr = GX_VA_POS + __builtin_ctz(m);
      if (g_gxState.arrays[attr].cachedRange.size == 0) {
        storageNeed += g_gxState.arrays[attr].size + 256;
      }
    }
    const size_t prevVtx = canMergeLegacy ? size_t(lastDraw->vtxCount) : (canMergeScene ? size_t(sceneTail->vertices) : 0);
    const size_t idxNeed = size_t(vtxCount) * 12 + (canMerge ? prevVtx * 2 : 0) + 64 * 1024;
    if (!gfx::frame_has_room(totalVtxBytes + 64 * 1024, idxNeed, 64 * 1024, storageNeed)) {
      // RL-NX: Dropping GPU work must not consume the next command.
      gfx::note_dropped_draw();
      return;
    }
  }

  // Push raw vertex data to buffer. Merged draws must remain contiguous with the previous range.
  gfx::Range vertRange = gfx::push_verts(vertexData.data(), vtxCount * vtxSize, canMerge ? 0 : 4);

  // RL-NX (Stage90): Merge consecutive identical-state immediate draws into native scene batch tail.
  if (canMergeScene) {
    u32 numIndices = 0;
    gfx::Range idxRange{};
    const bool hadIndexRange = sceneTail->indices.size != 0;
    const bool lastPlain = sceneTail->indexCount == 0 && !hadIndexRange;
    const bool indexed = !lastPlain || prim != GX_TRIANGLES || (sceneTail->vertices % 3) != 0;
    if (indexed) {
      // RL-NX (Stage107): Always write merged scene indices directly into GPU staging buffer.
      const u32 prevCnt = lastPlain ? calc_idx_count(GX_TRIANGLES, sceneTail->vertices) : 0;
      const u32 curCnt = calc_idx_count(prim, vtxCount);
      const u32 totalCnt = prevCnt + curCnt;
      if (totalCnt > 0) {
        if (auto* raw = gfx::reserve_indices(size_t(totalCnt) * sizeof(u16), hadIndexRange ? 0 : 4, idxRange)) {
          u16* dst = reinterpret_cast<u16*>(raw);
          if (lastPlain) {
            sceneTail->indexCount = write_idx_direct(dst, GX_TRIANGLES, 0, sceneTail->vertices);
            dst += prevCnt;
          }
          numIndices = write_idx_direct(dst, prim, sceneTail->vertices, vtxCount);
        }
      }
    }
    CHECK(sceneLastVert.offset + sceneLastVert.size == vertRange.offset,
          "Non-consecutive scene immediate vertex ranges ({} < {})",
          sceneLastVert.offset + sceneLastVert.size, vertRange.offset);
    if (hadIndexRange) {
      CHECK(sceneTail->indices.offset + sceneTail->indices.size == idxRange.offset,
            "Non-consecutive scene immediate index ranges ({} < {})",
            sceneTail->indices.offset + sceneTail->indices.size, idxRange.offset);
    }
    sceneRt->commit_immediate_merge(vertRange.size, idxRange, vtxCount, numIndices);
    gfx::detail::increment_merged_draw_count();
    return;
  }

  // Try to merge with previous draw call
  if (canMergeLegacy) {
    u32 numIndices = 0;
    gfx::Range idxRange{};
    const bool hadIndexRange = lastDraw->idxRange.size != 0;
    // The merged draw stays non-indexed only if both parts are plain lists of whole triangles;
    // otherwise index both (a previous draw without indices may also be an empty strip/fan,
    // whose leftover vertices must not pair up with this draw's).
    const bool lastPlain = lastDraw->indexCount == 0 && !hadIndexRange;
    const bool indexed = !lastPlain || prim != GX_TRIANGLES || (lastDraw->vtxCount % 3) != 0;
    if (indexed) {
      // RL-NX (Stage107): Always write merged legacy indices directly into GPU staging buffer.
      const u32 prevCnt = lastPlain ? calc_idx_count(GX_TRIANGLES, lastDraw->vtxCount) : 0;
      const u32 curCnt = calc_idx_count(prim, vtxCount);
      const u32 totalCnt = prevCnt + curCnt;
      if (totalCnt > 0) {
        if (auto* raw = gfx::reserve_indices(size_t(totalCnt) * sizeof(u16), hadIndexRange ? 0 : 4, idxRange)) {
          u16* dst = reinterpret_cast<u16*>(raw);
          if (lastPlain) {
            lastDraw->indexCount = write_idx_direct(dst, GX_TRIANGLES, 0, lastDraw->vtxCount);
            dst += prevCnt;
          }
          numIndices = write_idx_direct(dst, prim, lastDraw->vtxCount, vtxCount);
        }
      }
    }
    CHECK(lastDraw->vertRange.offset + lastDraw->vertRange.size == vertRange.offset,
          "Non-consecutive vertex ranges ({} < {})", lastDraw->vertRange.offset + lastDraw->vertRange.size,
          vertRange.offset);
    if (hadIndexRange) {
      CHECK(lastDraw->idxRange.offset + lastDraw->idxRange.size == idxRange.offset,
            "Non-consecutive index ranges ({} < {})", lastDraw->idxRange.offset + lastDraw->idxRange.size,
            idxRange.offset);
    }
    lastDraw->vertRange.size += vertRange.size;
    if (lastDraw->idxRange.size == 0) {
      lastDraw->idxRange = idxRange;
    } else {
      lastDraw->idxRange.size += idxRange.size;
    }
    lastDraw->vtxCount += vtxCount;
    lastDraw->indexCount += numIndices;
    gfx::detail::increment_merged_draw_count();
    return;
  }

  handle_draw_unmerged(prim, fmt, vtxCount, vertRange);
}

// RL-NX (Stage75): Replace per-primitive geometry preparation with a compiled mesh submission.
// Policy-dependent paths replay original draws; no draw ordering, state, or memory-observation boundary moves.
// RL-NX (Stage148): unmerged compiled-mesh replay reuse. Threshold in vertex bytes; counters for [pm-148].
constexpr size_t kMeshReuseMin = 2048;
std::atomic<uint64_t> sMeshReuseHits{0}, sMeshReuseMisses{0}, sMeshReuseBytes{0};
// RL-NX (Stage186): where this frame's copy of a mesh's vertices and indices lies (Stage148's table, split out).
struct MeshRanges { uint64_t serial = 0; u32 frame = UINT32_MAX; gfx::Range v{}, ix{}; };
static MeshRanges& mesh_ranges(const rlnx::gxmesh::Mesh& mesh) noexcept {
  static std::array<MeshRanges, 256> table{};
  return table[(mesh.serial * 0x9e3779b97f4a7c15ull) >> 56];
}

#ifdef __SWITCH__
// RL-NX (Stage186): the draw just recorded for this mesh may take more pieces.
static void start_pieces(const rlnx::gxmesh::Mesh& mesh) noexcept {
  if (!sPiecesOn || !sDrawCache.shaderInfo.mtxPool || sDrawCache.uniformUber || !sMaterialNow) return;
  auto* draw = gfx::last_gx_draw(true);
  if (!draw || draw->vtxCount != mesh.vertexCount || draw->indexCount != mesh.indexCount) return;
  sPieces.draw = draw;
  sPieces.frame = gfx::current_frame();
  sPieces.vertices = draw->vtxCount;
  sPieces.indices = draw->indexCount;
}

// RL-NX (Stage186): adds the mesh to the draw before it. False, with nothing changed, when it needs a draw of its own.
static bool append_piece(const rlnx::gxmesh::Mesh& mesh, GXVtxFmt fmt, size_t storage) noexcept {
  namespace pc = rlnx::pieces;
  auto& b = sPieces;
  auto& s = g_gxState;
  auto& cache = sDrawCache;
  if (!b.draw || b.frame != gfx::current_frame()) return false;
#if defined(RL_NX_PCTEST) // R2_PIECES_FLIP=1: off and on in turns of 64 frames, for pictures of a paused scene
  static const bool flip = std::getenv("R2_PIECES_FLIP") != nullptr;
  if (flip && (gfx::current_frame() >> 6 & 1u)) return false;
#endif
  auto* draw = gfx::last_gx_draw(true);
  // a merge or a terrain strip may have grown the first draw: it is no single piece any more
  if (draw != b.draw || draw->vtxCount != b.vertices || draw->indexCount != b.indices) return false;
  const u8 used = static_cast<u8>(cache.shaderInfo.sampledTextures.to_ulong() | cache.shaderInfo.sampledIndTextures.to_ulong());
  if ((s.dirty & (DirtyPipeline | DirtyUniform)) || ((s.dirty & DirtyTextures) && (s.dirtyTexMask & used)) ||
      !cache.hasPipeline || cache.tiles || cache.uniformUber || cache.lineMode || cache.fmt != fmt || cache.lastDrawFmt != fmt ||
      !cache.shaderInfo.mtxPool || !sMaterialNow || cache.bindGeneration != texture::current_bind_generation() ||
      cache.targetLayoutKey != gfx::get_render_target_layout_key() || draw->immediateData.currentPnMtx != s.currentPnMtx ||
      draw->dstAlpha != s.dstAlpha || draw->instanceCount != 1) {
    ++sPieces186[3];
    return false;
  }
  auto& m = *sMaterialNow;
  if (m.piece != 2) {
    if (!m.piece) {
      static PipelineConfig config;
      config = {};
      populate_pipeline_config(config, s, GX_TRIANGLES, fmt);
      config.shaderConfig.pieces = true;
      m.pieceRef = gfx::pipeline_ref(config);
      m.piece = 1;
    }
    if (!gfx::pipeline_ready(m.pieceRef)) {
      ++sPieces186[2];
      return false;
    }
    m.piece = 2;
  }
  const u32 first = (b.vertices + 3u) & ~3u;
  if (first + mesh.vertexCount > pc::kMaxVertices || (b.open && b.count == pc::kMaxPieces)) return false;
  // with the draw's records and table, which flush_pieces writes
  if (!gfx::frame_has_room(mesh.vertices.size() + 65536u, mesh.indices.size() * 2u + 65536u, 65536u,
                           storage + sizeof b.records + sizeof b.table)) {
    ++sPieces186[4];
    return false;
  }
  if (!b.open) {
    const u32* words = pool_words_last();
    if (!words) return false;
    auto& r = b.records[0];
    std::memcpy(r.w + pc::kMatrices, words, 31u * 4u);
    std::memcpy(r.w + pc::kArrays, draw->immediateData.arrayStart.data(), 12u * 4u);
    r.w[pc::kVertices] = draw->immediateData.vtxStart;
    r.w[pc::kFirst] = 0;
    b.count = 1;
    b.open = true;
    draw->pipeline = m.pieceRef;
    draw->vertRange = {};
    draw->immediateData.tileRecords = UINT32_MAX; // set by flush_pieces; keeps every other merge away until then
  }
  auto& r = b.records[b.count++];
  std::memcpy(r.w + pc::kMatrices, pool_words_now(), 31u * 4u);
  std::memset(r.w + pc::kArrays, 0, 12u * 4u);
  for (u32 a = indexed_attr_mask(s); a != 0; a &= a - 1u) {
    const u32 i = static_cast<u32>(__builtin_ctz(a));
    auto& array = s.arrays[GX_VA_POS + i];
    if (array.cachedRange.size == 0) array.cachedRange = push_storage_dedup(array.data, array.size);
    r.w[pc::kArrays + i] = array.cachedRange.offset;
  }
  auto& e = mesh_ranges(mesh);
  if (e.serial == mesh.serial && e.frame == b.frame) {
    sMeshReuseHits.fetch_add(1, std::memory_order_relaxed);
    sMeshReuseBytes.fetch_add(mesh.vertices.size(), std::memory_order_relaxed);
  } else {
    e = {mesh.serial, b.frame, gfx::push_verts(mesh.vertices.data(), mesh.vertices.size(), 4), {}};
    sMeshReuseMisses.fetch_add(1, std::memory_order_relaxed);
  }
  r.w[pc::kVertices] = e.v.offset;
  r.w[pc::kFirst] = first;
  gfx::Range ix{};
  auto* out = reinterpret_cast<u16*>(gfx::reserve_indices(size_t(mesh.indexCount) * 2u, 0, ix));
  CHECK(out && draw->idxRange.offset + draw->idxRange.size == ix.offset, "piece index append must be contiguous");
  for (u32 i = 0; i < mesh.indexCount; ++i) out[i] = u16(first + mesh.indices[i]);
#if defined(RL_NX_PCTEST) // R2_STATE_VERIFY: what the shader will read is the state of this piece
  if (sMaterialsVerify) {
    u32 bad = 0;
    const auto same = [&](u32 slot, const void* want) { bad += std::memcmp(gfx::recorded_bytes(true, r.w[slot] * 4u), want, 48) != 0; };
    for (u32 i = 0; i < MaxPnMtx; ++i) same(i, &s.pnMtx[i].pos), same(21u + i, &s.pnMtx[i].nrm);
    for (u32 i = 0; i < MaxTexMtx; ++i) same(10u + i, &s.texMtxs[i]);
    bad += 100u * (std::memcmp(gfx::recorded_bytes(false, r.w[pc::kVertices]), mesh.vertices.data(), mesh.vertices.size()) != 0);
    u32 n = 0;
    for (u32 a = indexed_attr_mask(s); a != 0; a &= a - 1u, ++n) {
      const u32 i = static_cast<u32>(__builtin_ctz(a));
      const auto& array = s.arrays[GX_VA_POS + i];
      // a growing array (Stage173) is copied up to the largest index used so far
      bad += 1000u * (std::memcmp(gfx::recorded_bytes(true, r.w[pc::kArrays + i]), array.data, std::min<size_t>(array.size, 64)) != 0);
    }
    static uint64_t checked = 0, wrong = 0;
    if (bad && ++wrong <= 20) Log.error("R2_STATE_VERIFY: piece {} of {} differs from the state ({})", b.count, mesh.serial, bad);
    if ((++checked & 0xFFFFF) == 0) Log.info("piece check: {} pieces, {} wrong", checked, wrong);
  }
#endif
  draw->idxRange.size += ix.size;
  draw->indexCount = b.indices += mesh.indexCount;
  draw->vtxCount = b.vertices = first + mesh.vertexCount;
  s.dirty &= ~(DirtyUniformMtx | DirtyImmediates);
  return true;
}
#endif

static bool draw_compiled_mesh(const rlnx::gxmesh::Mesh& mesh) noexcept {
 auto& state=g_gxState;auto& cache=sDrawCache;const auto fmt=static_cast<GXVtxFmt>(mesh.format);
 if(state.projType==GX_ORTHOGRAPHIC||state.fillScreen||state.zFreeze||state.cullMode==GX_CULL_ALL||reads_nbt_cache(fmt)||
    state.vtxDesc[GX_VA_POS]==GX_NONE||calc_vtx_size(fmt)!=mesh.stride)return false;
 const auto layout=pos_layout(fmt);const auto& plan=mesh.input;
 if(!layout.valid||layout.posOffset!=plan.posOffset||unsigned(layout.posType)!=plan.posType||
    unsigned(layout.compType)!=plan.compType||layout.cnt!=plan.components||layout.size!=plan.componentSize||
    layout.frac!=plan.frac||layout.mtxIdxOffset!=plan.matrixOffset)return false;
#if defined(RL_NX_PCTEST)
 dump_draw186('M',mesh.serial,fmt,mesh.vertexCount); // RL-NX (Stage186)
#endif
 const auto ps=widescreen_scale(fmt,mesh.vertices.data(),mesh.vertexCount,mesh.stride,GX_TRIANGLES);
 if(ps.x!=state.projXScale||ps.y!=state.projYScale||ps.xOffset!=state.projXOffsetScale||ps.xAdd!=state.projXAdd||ps.yAdd!=state.projYAdd){
  state.projXScale=ps.x;state.projYScale=ps.y;state.projXOffsetScale=ps.xOffset;state.projXAdd=ps.xAdd;state.projYAdd=ps.yAdd;state.dirty|=DirtyUniform;++state.projGen; // RL-NX (Stage129):
 }
#ifdef __SWITCH__
  if (sMtxBatch.active) flush_mtx_batch(); // RL-NX (Stage156): keep compiled mesh merges separate from mtx-batched grids.
#endif
 const bool clean=state_clean_for_cached_draw(state,cache)&&fmt==cache.lastDrawFmt&&cache.lineMode==0;
 auto* previous=clean?gfx::get_last_draw_command<DrawData>():nullptr;
#ifdef __SWITCH__
 if(previous&&has_fixed_table(previous))previous=nullptr; // RL-NX (Stage172)
#endif
 if(previous&&previous->instanceCount==1&&uint64_t(previous->vtxCount)+mesh.vertexCount>65535)return false; // RL-NX: preserve original overflow path.
 const bool merge=previous&&previous->instanceCount==1;
 size_t storage=64*1024;for(int i=GX_VA_POS;i<=GX_VA_TEX7;++i)if((state.vtxDesc[i]==GX_INDEX8||state.vtxDesc[i]==GX_INDEX16)&&state.arrays[i].cachedRange.size==0)storage+=state.arrays[i].size+256;
 const size_t indexBytes=mesh.indices.size()*2+(merge?size_t(previous->vtxCount)*2:0)+64*1024;
 // RL-NX: Preserve partial-frame overflow behavior by replaying smaller original draws if the bundle cannot fit.
 if(!gfx::frame_has_room(mesh.vertices.size()+64*1024,indexBytes,64*1024,storage))return false;
 // RL-NX: State-cache generation and reference observations retain original per-draw order;
 // geometry conversion, array scans, resource setup and GPU uploads are performed once per mesh.
 // RL-NX (Stage104): No state changes occur between mesh draws; only the final draw's zfreeze ref and NBT survive.
 if(!mesh.draws.empty()){
  const auto& draw=mesh.draws.back();
  const auto* last=mesh.vertices.data()+size_t(draw.vertexBase)*mesh.stride;
  note_zfreeze_reference_layout(layout,last+(draw.vertices-3)*mesh.stride,mesh.stride);
  note_nbt(fmt,last+(draw.vertices-1)*mesh.stride);
 }
 // RL-NX (Stage87): Persistent GPU geometry + cached material + split-component native scene path.
 if(rlnxNativeSceneActive()){
  if(auto* sceneRt=scene::NativeSceneRuntime::ensure_active()){
   if(sceneRt->try_submit_compiled_mesh(mesh,state)){
    cache.hasPipeline=false;cache.uniformRange={};
    cache.lastDrawFmt=fmt;cache.lineMode=0;
    cache.zFreezePlaneGen=state.zFreezePlaneGen;cache.nbtCacheGen=state.nbtCacheGen;
    state.dirty=0;
    for(size_t i=1;i<mesh.draws.size();++i)gfx::detail::increment_merged_draw_count();
    return true;
   }
  }
 }
#ifdef __SWITCH__
 if(!merge&&append_piece(mesh,fmt,storage)){ // RL-NX (Stage186)
  gfx::detail::increment_merged_draw_count(unsigned(mesh.draws.size()));
  return true;
 }
#endif
#ifdef __SWITCH__
 if(merge && s136::on(s136::Stage138)){
  const bool indexed=previous->idxRange.size!=0;
  const u32 base=previous->vtxCount;
  const u32 prefix=indexed?0:base;
  const u32 count=prefix+mesh.indexCount;
  gfx::Range ix{};
  // Reserve only after all rejection checks. Do not stage a second vector.
  auto* out=reinterpret_cast<u16*>(gfx::reserve_indices(size_t(count)*2,indexed?0:4,ix));
  if(!out) return false;
  for(u32 i=0;i<prefix;++i) out[i]=u16(i);
  for(u32 i=0;i<mesh.indexCount;++i) out[prefix+i]=u16(base+mesh.indices[i]);
  const auto v=gfx::push_verts(mesh.vertices.data(),mesh.vertices.size(),0);
  CHECK(previous->vertRange.offset+previous->vertRange.size==v.offset,"mesh vertex append must be contiguous");
  previous->vertRange.size+=v.size;
  previous->vtxCount+=mesh.vertexCount;
  if(indexed){
   CHECK(previous->idxRange.offset+previous->idxRange.size==ix.offset,"mesh index append must be contiguous");
   previous->idxRange.size+=ix.size;
   previous->indexCount+=mesh.indexCount;
  }else{previous->idxRange=ix;previous->indexCount=count;}
  s136::note138(s136::Rebased,count);
 }else
#endif
 if(merge){
  static std::vector<u16> rebased;rebased.clear();const bool indexed=previous->idxRange.size!=0;
  if(!indexed){rebased.reserve(previous->vtxCount+mesh.indexCount);for(u32 i=0;i<previous->vtxCount;++i)rebased.push_back(u16(i));}
  else rebased.reserve(mesh.indexCount);
  for(u16 i:mesh.indices)rebased.push_back(u16(previous->vtxCount+i));
  const auto v=gfx::push_verts(mesh.vertices.data(),mesh.vertices.size(),0);
  const auto ix=gfx::push_indices(reinterpret_cast<const u8*>(rebased.data()),rebased.size()*2,indexed?0:4);
  CHECK(previous->vertRange.offset+previous->vertRange.size==v.offset,"mesh vertex append must be contiguous");
  if(indexed)CHECK(previous->idxRange.offset+previous->idxRange.size==ix.offset,"mesh index append must be contiguous");
  previous->vertRange.size+=v.size;previous->vtxCount+=mesh.vertexCount;
  if(indexed){previous->idxRange.size+=ix.size;previous->indexCount+=mesh.indexCount;}
  else{previous->idxRange=ix;previous->indexCount=u32(rebased.size());}
 }else{
#ifdef __SWITCH__
  // RL-NX (Stage148): a compiled mesh is immutable while leased, so a second unmerged replay in the same
  // frame packet can draw the vertex and index ranges its first replay pushed. Keyed by the mesh's
  // unique serial and the frame. get_last_draw_command never offers such a draw for merging.
  // Small meshes keep copying: the copy is cheaper than the merge a reused range forgoes.
  if(s136::on(s136::Stage138)&&mesh.vertices.size()>=kMeshReuseMin){
   const u32 frame=gfx::current_frame();
   auto& e=mesh_ranges(mesh); // RL-NX (Stage186)
   if(e.serial==mesh.serial&&e.frame==frame){
    // RL-NX (Stage186): a piece needs only the vertices, and a draw that may take pieces needs its own indices last
    if(sPiecesOn||!e.ix.size)e.ix=gfx::push_indices(reinterpret_cast<const u8*>(mesh.indices.data()),mesh.indices.size()*2,4);
    sMeshReuseHits.fetch_add(1,std::memory_order_relaxed);
    sMeshReuseBytes.fetch_add(mesh.vertices.size()+mesh.indices.size()*2,std::memory_order_relaxed);
    push_gx_draw(GX_TRIANGLES,fmt,u16(mesh.vertexCount),e.v,e.ix,mesh.indexCount);
   }else{
    const auto v=gfx::push_verts(mesh.vertices.data(),mesh.vertices.size(),4);
    const auto ix=gfx::push_indices(reinterpret_cast<const u8*>(mesh.indices.data()),mesh.indices.size()*2,4);
    e={mesh.serial,frame,v,ix};
    sMeshReuseMisses.fetch_add(1,std::memory_order_relaxed);
    push_gx_draw(GX_TRIANGLES,fmt,u16(mesh.vertexCount),v,ix,mesh.indexCount);
   }
  }else
#endif
  {
  const auto v=gfx::push_verts(mesh.vertices.data(),mesh.vertices.size(),4);
  const auto ix=gfx::push_indices(reinterpret_cast<const u8*>(mesh.indices.data()),mesh.indices.size()*2,4);
  push_gx_draw(GX_TRIANGLES,fmt,u16(mesh.vertexCount),v,ix,mesh.indexCount);
  }
#ifdef __SWITCH__
  start_pieces(mesh); // RL-NX (Stage186)
#endif
 }
#ifdef __SWITCH__
 if(s136::on(s136::Stage138)) gfx::detail::increment_merged_draw_count(unsigned(mesh.draws.size())-(merge?0:1));
 else
#endif
 for(size_t i=merge?0:1;i<mesh.draws.size();++i)gfx::detail::increment_merged_draw_count();
 return true;
}

// RL-NX: Stage 67 both transports use one array-state consumer and dirty/cache rules.
static void apply_array(u32 attrIdx,void* newData,u32 arraySize,bool le) noexcept {
    auto& array = g_gxState.arrays[attrIdx];
    if (array.data != newData || array.size != arraySize || array.le != le) {
      if (array.le != le) {
        // Endianness is baked into the shader
        g_gxState.dirty |= DirtyPipeline;
      }
      array.data = newData;
      array.size = arraySize;
      array.le = le;
      array.cachedRange = {};
      g_gxState.dirty |= DirtyImmediates;
    }
}

// RL-NX: Stage 67 native fields are copied out, not dereferenced at unaligned stream addresses.
static bool handle_decoded(ByteReader& reader) noexcept {
  using namespace rlnx::gxdecode;
  const auto fields=reader.take(7);
  Header h{};std::memcpy(reinterpret_cast<u8*>(&h)+1,fields.data(),7);
  static u64 calls=0,totals[6]{};
  AURORA_ASSERT(unsigned(h.kind)<7,"invalid decoded kind {}",unsigned(h.kind));
  if(unsigned(h.kind)<5)totals[unsigned(h.kind)]+=h.kind==Kind::Bp?h.count:1;
  else if(h.kind==Kind::PreparedDraw)++totals[3];
  totals[5]+=h.kind==Kind::Bp?4*h.count+8:h.kind==Kind::Xf?4*h.count+8:h.kind==Kind::Array?17:h.kind==Kind::InputPlan?sizeof(rlnx::gxprep::InputPlan)+8:h.kind==Kind::PreparedDraw?12:8; // RL-NX: Stage69 native metadata accounting.
  if((calls&255)==0)for(unsigned i=0;i<6;++i)s_decodedPublished[i].store(totals[i],std::memory_order_relaxed);
  if(++calls==1)Log.info("GX DECODED FIFO executed: typed state/draw records");
  switch(h.kind) {
  case Kind::InputPlan: {
    AURORA_ASSERT(h.count<8,"invalid input format {}",h.count);
    auto& saved=sPreparedInputs[h.count];
    std::memcpy(&saved.plan,reader.take(sizeof(saved.plan)).data(),sizeof(saved.plan));saved.version=h.arg;saved.checked=~0ull;
    rlnx::gxprep::note(0);break;
  }
  case Kind::PreparedDraw: {
    const u32 version=load<u32>(reader.take(4).data());auto& saved=sPreparedInputs[h.arg&7];
    AURORA_ASSERT(version && saved.version==version,"stale prepared input plan");
    // RL-NX: Stage69 validate once per input mutation, including raw/API CP paths.
    // Unsupported/incomplete formats keep the original decoder rather than trusting a plan.
    if(saved.checked!=g_gxState.inputGeneration) {
      const auto fmt=static_cast<GXVtxFmt>(h.arg&7);const auto l=pos_layout(fmt);const auto& p=saved.plan;
      saved.compatible=calc_vtx_size(fmt)==p.stride && l.valid==(p.posType!=0) &&
        (!l.valid || (l.posOffset==p.posOffset && unsigned(l.posType)==p.posType &&
         unsigned(l.compType)==p.compType && l.cnt==p.components && l.size==p.componentSize &&
         l.frac==p.frac && l.mtxIdxOffset==p.matrixOffset));
      saved.checked=g_gxState.inputGeneration;
    }
    if(saved.compatible) {
      static bool reported=false;if(!reported){reported=true;Log.info("GX PREPARED input executed: shared vertex plan");}
      rlnx::gxprep::note(1);
    }
    draw_prim(static_cast<GXPrimitive>(h.arg&CP_OPCODE_MASK),static_cast<GXVtxFmt>(h.arg&CP_VAT_MASK),h.count,reader,saved.compatible?&saved.plan:nullptr);
    break;
  }
  case Kind::Bp:
    for(u32 i=0;i<h.count;++i) {
      const u32 value=load<u32>(reader.take(4).data());
      // RL-NX (Stage164): Inline BP 0xFE + unchanged-register fast-reject skips cross-TU handle_bp().
      const u32 regId = value >> 24;
      if (regId == 0xFEu) {
        g_gxState.bpRegCache[0xFE] = value & 0x00FFFFFFu;
      } else if (g_gxState.bpRegCache[0xFE] == 0x00FFFFFFu &&
                 regId != 0x52u && regId != 0x65u && regId != 0x45u &&
                 g_gxState.bpRegValid.test(regId) && g_gxState.bpRegCache[regId] == value) [[likely]] {
      } else {
        handle_bp(value);
        // RL-NX: Stop at the same draw-done boundary. Producer seals draw-done runs immediately.
        if(regId==GX_BP_REG_DRAWDONE) {
          AURORA_ASSERT(i+1==h.count,"decoded draw-done must end its BP run");return true;
        }
      }
    }
    break;
  case Kind::Cp: handle_cp(u8(h.count),h.arg);break;
  case Kind::Xf: handle_xf(u16(h.arg),reader.take(u32(h.count)*4));break;
  case Kind::Draw:
    draw_prim(static_cast<GXPrimitive>(h.arg&CP_OPCODE_MASK),static_cast<GXVtxFmt>(h.arg&CP_VAT_MASK),h.count,reader);
    break;
  case Kind::Array: {
    AURORA_ASSERT(h.count<16,"invalid decoded array slot {}",h.count);
    const auto data=reinterpret_cast<void*>(load<u64>(reader.take(8).data()));
    const bool le=reader.read<u8>()==1;
    apply_array(h.count+GX_VA_POS,data,h.arg,le);
    break;
  }
  default: FATAL("invalid decoded record {}",unsigned(h.kind));
  }
  return false;
}
static void handle_draw(u8 cmd, ByteReader& reader) noexcept {
  const auto fmt = static_cast<GXVtxFmt>(cmd & CP_VAT_MASK);
  const auto prim = static_cast<GXPrimitive>(cmd & CP_OPCODE_MASK);
  draw_prim(prim, fmt, reader.read<u16>(), reader);
}

void handle_aurora(ByteReader& reader) noexcept {
  ZoneScoped;
  const u16 subCmd = reader.read<u16>();

  if (subCmd == GX_AURORA_LOAD_VIEWPORT_RENDER) {
    const f32 left = reader.read<f32>();
    const f32 top = reader.read<f32>();
    const f32 width = reader.read<f32>();
    const f32 height = reader.read<f32>();
    const f32 nearZ = reader.read<f32>();
    const f32 farZ = reader.read<f32>();
    set_render_viewport({
        .left = left,
        .top = top,
        .width = width,
        .height = height,
        .znear = nearZ,
        .zfar = farZ,
    });
  } else if (subCmd == GX_AURORA_LOAD_SCISSOR_RENDER) {
    const s32 left = reader.read<s32>();
    const s32 top = reader.read<s32>();
    const s32 width = reader.read<s32>();
    const s32 height = reader.read<s32>();
    set_render_scissor({left, top, width, height});
  } else if (subCmd == GX_AURORA_LOAD_PROJECTION_FULL) {
    auto& proj = g_gxState.proj;
    for (int r = 0; r < 4; ++r) {
      for (int c = 0; c < 4; ++c) {
        proj[r][c] = reader.read<f32>();
      }
    }
    // Invalidate projection XF regs
    for (u32 reg = 0x20; reg <= 0x26; ++reg) {
      g_gxState.xfRegValid.reset(reg);
    }
    g_gxState.dirty |= DirtyUniform;
    ++g_gxState.projGen; // RL-NX (Stage129):
  } else if (subCmd >= GX_AURORA_LOAD_ARRAYBASE && subCmd <= (GX_AURORA_LOAD_ARRAYBASE | 0x0f)) {
    const u32 attrIdx = subCmd - GX_AURORA_LOAD_ARRAYBASE + GX_VA_POS;
    const u64 arrayAddr = reader.read<u64>();
    const u32 arraySize = reader.read<u32>();
    const bool le = reader.read<u8>() == 1;

    apply_array(attrIdx,reinterpret_cast<void*>(arrayAddr),arraySize,le);
  } else if (subCmd == GX_AURORA_LOAD_TEXOBJ) {
    const auto texMapId = reader.read<u8>();
    CHECK(texMapId < MaxTextures, "invalid texture map id {}", texMapId);
    auto& slot = g_gxState.loadedTextures[texMapId];
    const auto newData = reinterpret_cast<const void*>(reader.read<u64>());
    const u32 newWidth = reader.read<u32>();
    const u32 newHeight = reader.read<u32>();
    const auto newFormat = static_cast<GXTexFmt>(reader.read<u32>());
    const auto newTlut = static_cast<GXTlut>(reader.read<u32>());
    u8 newFlags = slot.flags & ~0x80u; // Reset no-cache flag
    if (reader.read<u8>() != 0) {
      newFlags |= 1u;
    } else {
      newFlags &= ~1u;
    }
    const u32 newTexObjId = reader.read<u32>();
    const u32 newTexDataVersion = reader.read<u32>();
    if (slot.data != newData || slot.mWidth != newWidth || slot.mHeight != newHeight ||
        slot.mFormat != static_cast<u32>(newFormat) || slot.tlut != newTlut || slot.flags != newFlags ||
        slot.texObjId != newTexObjId || slot.texDataVersion != newTexDataVersion) {
      slot.data = newData;
      slot.mWidth = newWidth;
      slot.mHeight = newHeight;
      slot.mFormat = newFormat;
      slot.tlut = newTlut;
      slot.flags = newFlags;
      slot.texObjId = newTexObjId;
      slot.texDataVersion = newTexDataVersion;
      g_gxState.dirty |= DirtyTextures;
      g_gxState.dirtyTexMask |= static_cast<u8>(1u << texMapId); // RL-NX (Stage152): per-slot dirty mask.
    }
  } else if (subCmd == GX_AURORA_SET_TEX_IMG_PTR) {
    const auto texMapId = reader.read<u8>();
    CHECK(texMapId < MaxTextures, "invalid texture map id {}", texMapId);
    auto& slot = g_gxState.loadedTextures[texMapId];
    const auto newData = reinterpret_cast<const void*>(reader.read<u64>());
    if (slot.data != newData) {
      slot.data = newData;
      slot.texObjId = 0;
      slot.texDataVersion = 0;
      g_gxState.dirty |= DirtyTextures;
      g_gxState.dirtyTexMask |= static_cast<u8>(1u << texMapId); // RL-NX (Stage152): per-slot dirty mask.
    }
  } else if (subCmd == GX_AURORA_LOAD_TLUT) {
    const auto idx = reader.read<u8>();
    CHECK(idx < MaxTluts, "invalid tlut slot {}", idx);
    auto& slot = g_gxState.loadedTluts[idx];
    const auto newData = reinterpret_cast<const void*>(reader.read<u64>());
    const auto newFormat = static_cast<GXTlutFmt>(reader.read<u32>());
    const u16 newNumEntries = reader.read<u16>();
    const u32 newTlutObjId = reader.read<u32>();
    const u32 newTlutDataVersion = reader.read<u32>();
    const u8 newFlags = slot.flags & ~0x80u; // Reset no-cache flag
    if (slot.data != newData || slot.format != newFormat || slot.numEntries != newNumEntries ||
        slot.tlutObjId != newTlutObjId || slot.tlutDataVersion != newTlutDataVersion || slot.flags != newFlags) {
      if (slot.tlutObjId != newTlutObjId || slot.tlutDataVersion != newTlutDataVersion) {
        texture::invalidate_bindings();
      }
      slot.data = newData;
      slot.format = newFormat;
      slot.numEntries = newNumEntries;
      slot.tlutObjId = newTlutObjId;
      slot.tlutDataVersion = newTlutDataVersion;
      slot.flags = newFlags;
      g_gxState.dirty |= DirtyTextures;
      g_gxState.dirtyTexMask = 0xFFu; // RL-NX (Stage152): TLUT change can affect any paletted slot.
    }
  } else if (subCmd == GX2_SET_POLYGON_OFFSET) {
    const f32 frontOffset = reader.read<f32>();
    const f32 frontScale = reader.read<f32>();
    const f32 backOffset = reader.read<f32>();
    const f32 backScale = reader.read<f32>();
    const f32 clamp = reader.read<f32>();
    if (g_gxState.frontOffset != frontOffset || g_gxState.frontScale != frontScale ||
        g_gxState.backOffset != backOffset || g_gxState.backScale != backScale || g_gxState.clamp != clamp) {
      g_gxState.frontOffset = frontOffset;
      g_gxState.frontScale = frontScale;
      g_gxState.backOffset = backOffset;
      g_gxState.backScale = backScale;
      g_gxState.clamp = clamp;
      g_gxState.dirty |= DirtyPipeline;
    }
  } else if (subCmd == GX_AURORA_SET_DRAWS_BLOCKING) {
    const bool blocking = reader.read<u8>() != 0;
    if (g_gxState.drawsBlocking != blocking) {
      g_gxState.drawsBlocking = blocking;
      g_gxState.dirty |= DirtyPipeline;
    }
  } else if (subCmd == GX_AURORA_LOAD_COPY_SRC) {
    const s32 left = reader.read<s32>();
    const s32 top = reader.read<s32>();
    const s32 width = reader.read<s32>();
    const s32 height = reader.read<s32>();
    g_gxState.texCopySrc = {left, top, width, height};
  } else if (subCmd == GX_AURORA_LOAD_COPY_DST) {
    g_gxState.texCopyDstWidth = reader.read<u32>();
    g_gxState.texCopyDstHeight = reader.read<u32>();
    g_gxState.texCopyFmt = static_cast<GXTexFmt>(reader.read<u32>());
    reader.skip(1); // mipmap is not implemented, but remains part of the command payload
    g_gxState.texCopyDstWide = true;
  } else if (subCmd == GX_AURORA_LOAD_COPY_DEST) {
    g_gxState.texCopyDest = reinterpret_cast<const void*>(reader.read<u64>());
  } else if (subCmd == GX_AURORA_LOAD_DISP_COPY_SRC) {
    const s32 left = reader.read<s32>();
    const s32 top = reader.read<s32>();
    const s32 width = reader.read<s32>();
    const s32 height = reader.read<s32>();
    g_gxState.dispCopySrc = {left, top, width, height};
  } else if (subCmd == GX_AURORA_LOAD_DISP_COPY_DST) {
    g_gxState.dispCopyDstY = reader.read<s32>();
    g_gxState.xfbHeight = reader.read<u32>();
  } else if (subCmd == GX_AURORA_SET_SCREEN_SPACE_2D) {
    const bool on = reader.read<u8>() != 0;
    if (on != g_gxState.screenSpace2D) {
      g_gxState.screenSpace2D = on;
      g_gxState.dirty |= DirtyUniform; // (the next draw decides its widescreen scales again)
    }
  } else if (subCmd == GX_AURORA_SET_FILL_SCREEN) {
    const bool on = reader.read<u8>() != 0;
    const f32 shiftX = reader.read<f32>();
    const f32 shiftY = reader.read<f32>();
    if (on != g_gxState.fillScreen || shiftX != g_gxState.fillShiftX || shiftY != g_gxState.fillShiftY) {
      g_gxState.fillScreen = on;
      g_gxState.fillShiftX = shiftX;
      g_gxState.fillShiftY = shiftY;
      g_gxState.dirty |= DirtyUniform; // (the next draw decides its scales again)
    }
  } else if (subCmd == GX_AURORA_READBACK_CAPTURE_PEEKS) {
    readback::handle_capture_peeks(reader);
  } else if (subCmd == GX_AURORA_READBACK_CAPTURE_COPIES) {
    readback::handle_capture_copies(reader);
  } else if (subCmd == GX_AURORA_BEGIN_OFFSCREEN) {
    const u32 width = reader.read<u32>();
    const u32 height = reader.read<u32>();
#ifdef __SWITCH__
    flush_mtx_batch(); // RL-NX (Stage161c)
#endif
    gfx::begin_offscreen(width, height);
  } else if (subCmd == GX_AURORA_END_OFFSCREEN) {
#ifdef __SWITCH__
    flush_mtx_batch(); // RL-NX (Stage161c)
#endif
    gfx::end_offscreen();
  } else if (subCmd == GX_AURORA_DESTROY_TEXOBJ) {
    evict_texture_object(reader.read<u32>());
  } else if (subCmd == GX_AURORA_DESTROY_TLUT) {
    evict_tlut_object(reader.read<u32>());
  } else if (subCmd == GX_AURORA_DESTROY_COPY_TEX) {
    evict_copy_texture(reinterpret_cast<const void*>(reader.read<u64>()));
  } else if (subCmd == GX_AURORA_DRAW_SIZED) {
    const u8 cmd = reader.read<u8>();
    const u32 byteLen = reader.read<u32>();
    const GXVtxFmt fmt = static_cast<GXVtxFmt>(cmd & CP_VAT_MASK);
    const GXPrimitive prim = static_cast<GXPrimitive>(cmd & CP_OPCODE_MASK);
    if (byteLen != 0) {
      u32 vtxSize;
      if (g_gxState.lastVtxFmt == fmt) {
        vtxSize = g_gxState.lastVtxSize;
      } else {
        vtxSize = calc_vtx_size(fmt);
      }
      AURORA_ASSERT(vtxSize != 0 && byteLen % vtxSize == 0,
                    "GX_AURORA_DRAW_SIZED: {} bytes is not a whole number of size-{} vertices", byteLen, vtxSize);
      u32 vtxCount = byteLen / vtxSize;
      AURORA_ASSERT(vtxCount <= 0xFFFF, "GX_AURORA_DRAW_SIZED: too many vertices ({})", vtxCount);
      draw_prim(prim, fmt, static_cast<u16>(vtxCount), reader);
    }
  } else if (subCmd == GX_AURORA_DRAW_INDEXED) {
    ZoneScopedN("DRAW_INDEXED");
    const u8 cmd = reader.read<u8>();
    const u16 vtxCount = reader.read<u16>();
    const u32 indexCount = reader.read<u32>();
    const GXVtxFmt fmt = static_cast<GXVtxFmt>(cmd & CP_VAT_MASK);
    const GXPrimitive prim = static_cast<GXPrimitive>(cmd & CP_OPCODE_MASK);
    AURORA_ASSERT(prim == GX_TRIANGLES, "GX_AURORA_DRAW_INDEXED: primitive must be GX_TRIANGLES, got {}",
                  static_cast<u32>(prim));
    const size_t idxBytes = static_cast<size_t>(indexCount) * sizeof(u16);
    // Index data is always host-endian; push it to the GPU buffer as-is
    const auto indexData = reader.take(idxBytes);
#ifdef __SWITCH__
    flush_mtx_batch(); // RL-NX (Stage172): before the new data; afterwards the open batch is no longer the last draw and lost its table
#endif
    const gfx::Range idxRange = gfx::push_indices(indexData.data(), indexData.size(), 4);
    u32 vtxSize;
    if (g_gxState.lastVtxFmt == fmt) {
      vtxSize = g_gxState.lastVtxSize;
    } else {
      vtxSize = calc_vtx_size(fmt);
    }
    const u32 totalVtxBytes = vtxCount * vtxSize;
    const auto vertexData = reader.take(totalVtxBytes);
    const gfx::Range vertRange = gfx::push_verts(vertexData.data(), vertexData.size(), 4);
    if (indexCount != 0) {
      flush_nbt(); // RL-NX (Stage168): this path does not ask reads_nbt_cache
      push_gx_draw(prim, fmt, vtxCount, vertRange, idxRange, indexCount);
    }
  } else if (subCmd == GX_AURORA_DEBUG_GROUP_PUSH) {
    auto label = reader.read_string();
    gfx::push_debug_group(std::move(label));
  } else if (subCmd == GX_AURORA_DEBUG_GROUP_POP) {
    pop_debug_group();
  } else if (subCmd == GX_AURORA_DEBUG_MARKER_INSERT) {
    auto label = reader.read_string();
    gfx::insert_debug_marker(std::move(label));
  } else if (subCmd == GX_AURORA_CLEAR) {
    const auto flags = reader.read<u8>();
    const gfx::ClipRect rect{
        .x = static_cast<int32_t>(reader.read<u32>()),
        .y = static_cast<int32_t>(reader.read<u32>()),
        .width = static_cast<int32_t>(reader.read<u32>()),
        .height = static_cast<int32_t>(reader.read<u32>()),
    };
    const GXColor color{reader.read<u8>(), reader.read<u8>(), reader.read<u8>(), reader.read<u8>()};
    const auto z = reader.read<u32>();
#ifdef __SWITCH__
    flush_mtx_batch(); // RL-NX (Stage161c)
#endif
    clear_efb(rect, (flags & 0x08) != 0, (flags & 0x01) != 0, (flags & 0x02) != 0, (flags & 0x04) != 0, color, z);
  }

  else {
    Log.error("Unknown Aurora subcommand: {:04X}", subCmd);
  }
}

#ifdef __SWITCH__
// RL-NX (Stage139/156): append a clean strip run OR a texMtx-only tile to an existing indexed draw.
// A dirty first strip still uses draw_prim to establish all material state.
static bool append_grid(const u8* row, u32 rows, u32 vertices) {
  auto& s=g_gxState;
  constexpr auto fmt=static_cast<GXVtxFmt>(0);
  const bool cleanDraw = state_clean_for_cached_draw(s, sDrawCache);
  bool mtxBatchTile = false;
  u32 slot = 0;
  if (!cleanDraw) {
    // RL-NX (Stage156/156c): Allow merging consecutive same-texture tiles when ONLY a single posMtx or texMtx changed.
    if ((s.dirty & ~DirtyTextures) != DirtyUniformMtx) { ++sBatch156[2]; return false; }
    if ((s.dirty & DirtyTextures) != 0 &&
        (s.dirtyTexMask & static_cast<u8>(sDrawCache.shaderInfo.sampledTextures.to_ulong() |
                                          sDrawCache.shaderInfo.sampledIndTextures.to_ulong())) != 0) {
      ++sBatch156[3];
      return false;
    }
    if (!sDrawCache.shaderInfo.mtxPool || sDrawCache.uniformUber) { ++sBatch156[4]; return false; }
    if (s.nrmMtxDirtyMask != 0) { ++sBatch156[5]; return false; }
    const bool oneTex = s.posMtxDirtyMask == 0 && s.texMtxDirtyMask != 0 &&
                        (s.texMtxDirtyMask & (s.texMtxDirtyMask - 1u)) == 0;
    const bool onePos = s.texMtxDirtyMask == 0 && s.posMtxDirtyMask != 0 &&
                        (s.posMtxDirtyMask & (s.posMtxDirtyMask - 1u)) == 0;
    if (!oneTex && !onePos) { ++sBatch156[5]; return false; }
    slot = onePos ? static_cast<u32>(__builtin_ctz(s.posMtxDirtyMask))
                  : (MaxPnMtx + static_cast<u32>(__builtin_ctz(s.texMtxDirtyMask)));
    mtxBatchTile = true;
#if defined(RL_NX_PCTEST) // RL-NX (Stage175): R2_MTX_BATCH=0: one draw per tile matrix
    static const bool batchOff = [] { const char* e = std::getenv("R2_MTX_BATCH"); return e && *e == '0'; }();
    if (batchOff) return false;
#endif
  }
  if (sDrawCache.lastDrawFmt!=fmt || sDrawCache.lineMode || s.zFreeze ||
      s.fillScreen || s.projType==GX_ORTHOGRAPHIC || s.cullMode==GX_CULL_ALL ||
      s.lastVtxFmt!=fmt || s.lastVtxSize!=8 || s.vtxDesc[GX_VA_POS]!=GX_INDEX16 ||
      (s.vtxDesc[GX_VA_NRM]!=GX_NONE && s.vtxFmts[fmt].attrs[GX_VA_NRM].cnt!=GX_NRM_XYZ) ||
      reads_nbt_cache(fmt) || rlnxNativeSceneActive()) { if (mtxBatchTile) ++sBatch156[9]; return false; }
  auto* prev=gfx::get_last_draw_command<DrawData>();
  if (!prev || prev->uniformRange.offset == sMtxBatch.flushedUniform || prev->instanceCount!=1 || !prev->idxRange.size ||
      prev->vtxCount+vertices>65535) { if (mtxBatchTile) ++sBatch156[8]; return false; }
  if (sMtxBatch.active && sMtxBatch.draw != prev) {
    flush_mtx_batch();
  }
  const bool needBatchRoom = mtxBatchTile || sMtxBatch.active; // RL-NX (Stage161c): enforce cap & headroom for clean appends to open batch
  if (mtxBatchTile) {
    if ((prev->vtxCount & 3u) != 0u || (vertices & 3u) != 0u || prev->vtxCount + vertices > 16384u) {
      ++sBatch156[6];
      return false;
    }
    if (sMtxBatch.active && sMtxBatch.slot != slot) { ++sBatch156[5]; return false; }
  } else if (sMtxBatch.active && ((vertices & 3u) != 0u || prev->vtxCount + vertices > 16384u)) {
    return false;
  }
  size_t storage=65536 + (needBatchRoom ? (64u + ((prev->vtxCount + vertices) >> 2) * 4u) : 0u);
  for (u32 m=indexed_attr_mask(s);m;m&=m-1) {
    const auto& a=s.arrays[GX_VA_POS+__builtin_ctz(m)];
    if (!a.cachedRange.size) storage+=a.size+256;
  }
  const u32 count=(vertices-2*rows)*3;
  u32 prevWord = 0;
  if (mtxBatchTile && !sMtxBatch.active) {
    // RL-NX (Stage156f): Validate pool_capture_header_224 BEFORE try_append_grid so a rejection never leaks indices.
    if (!pool_capture_header_224(sMtxBatch.header224, slot, prevWord)) { ++sBatch156[7]; return false; }
  }
  gfx::Range ix{}, vr{};
  u8* packed = nullptr;
  u16* out = nullptr;
  // RL-NX (Stage162): Single fused recording call replaces frame_has_room + reserve_indices + append_grid_vertices + increment_merged_draw_count.
  if (!gfx::try_append_grid(vertices * 8u, count * 2u,
                            vertices * 8u + 65536u, vertices * 12u + (prev->vtxCount + vertices) * 2u + 65536u,
                            65536u + (needBatchRoom ? 256u : 0u), storage, rows,
                            packed, vr, out, ix)) {
    if (mtxBatchTile) ++sBatch156[9];
    return false;
  }
  u32 batchNewWord = 0;
  if (mtxBatchTile) {
    if (!sMtxBatch.active) {
      sMtxBatch.active = true;
      sMtxBatch.draw = prev;
      sMtxBatch.slot = slot;
      sMtxBatch.lastMtxWord = prevWord;
      sMtxBatch.words[0] = slot;
      const u32 prevQuads = prev->vtxCount >> 2;
      for (u32 q = 0; q < prevQuads; ++q) sMtxBatch.words[1u + q] = prevWord;
      sMtxBatch.wordCount = 1u + prevQuads;
    }
    batchNewWord = pool_push_single_mtx(slot);
    sMtxBatch.lastMtxWord = batchNewWord;
    s.dirty &= ~DirtyUniformMtx;
    ++sBatch156[0];
  }
  // The parser bounds runs at 16 rows of at most 18 vertices. Preserve
  // original bytes and restart triangle winding at every strip boundary.
#ifdef __SWITCH__
  const auto grid145=s145::start<s145::Grids>();
#endif
  const u8* last=nullptr;
  u32 base=0;
  for (u32 i=0;i<rows;++i) {
    const unsigned n=row[2];
    const size_t nBytes = size_t(n) * 8u;
    u8* dstV = packed + size_t(base) * 8u;
    const u8* srcV = row + 3;
    // RL-NX (Stage162): Inline 16B/8B copy eliminates per-row PLT memmove in append_grid.
    size_t off = 0;
    while (off + 16u <= nBytes) {
      u64 a, b;
      std::memcpy(&a, srcV + off, 8);
      std::memcpy(&b, srcV + off + 8, 8);
      std::memcpy(dstV + off, &a, 8);
      std::memcpy(dstV + off + 8, &b, 8);
      off += 16u;
    }
    if (off < nBytes) {
      u64 a;
      std::memcpy(&a, srcV + off, 8);
      std::memcpy(dstV + off, &a, 8);
    }
    last=row+3+(n-3)*8;
    out+=write_idx_direct(out,GX_TRIANGLESTRIP,u16(prev->vtxCount+base),n);
    row+=3+n*8;
    base+=n;
  }
  if (sMtxBatch.active) {
    const u32 fillWord = mtxBatchTile ? batchNewWord : sMtxBatch.lastMtxWord;
    const u32 nQuads = vertices >> 2;
    u32 wc = sMtxBatch.wordCount;
    for (u32 q = 0; q < nQuads; ++q) sMtxBatch.words[wc + q] = fillWord;
    sMtxBatch.wordCount = wc + nQuads;
  }
  // Read from the CPU snapshot, never back from mapped GPU storage.
  if (sZRefSuperseded) ++sTotals168[1]; // RL-NX (Stage168)
  else { ++sTotals168[0]; note_zfreeze_reference(fmt,last,8); }
  CHECK(prev->vertRange.offset+prev->vertRange.size==vr.offset,"grid vertex append must be contiguous");
  CHECK(prev->idxRange.offset+prev->idxRange.size==ix.offset,"grid index append must be contiguous");
  prev->vertRange.size+=vr.size;
  prev->idxRange.size+=ix.size;
  prev->vtxCount+=vertices;
  prev->indexCount+=count;
#ifdef __SWITCH__
  s145::finish(grid145,s145::Grids,s145::GridTicks);
  s145::traffic.vertices+=vertices*8;
  s145::traffic.indices+=count*2;
#endif

  return true;
}
#endif

#ifdef __SWITCH__
void set_tile_texture(const rlnx::tiles::Texture& t) noexcept; // end of this file
// RL-NX (Stage173): one draw for a packet of tiles; its other textures are parts of that draw. Same preconditions as
// append_grid. Returns how many groups were drawn: the rest (all of them while the shader is still being built) go back to
// the strips. The first group's texture is in the state already.
uint64_t sTiles173[3]{}; // draws, tiles, tiles drawn as strips
uint64_t sTileRebased175 = 0; // RL-NX (Stage175): texture groups after a second draw of one packet: drawn from the wrong indices before
static u32 draw_tiles(const rlnx::tiles::Header& h, const u8* groups, const u8* records) noexcept {
  namespace tp = rlnx::tiles;
  auto& s = g_gxState;
  constexpr auto fmt = static_cast<GXVtxFmt>(0);
  const u32 row = h.xfReg / 4u;
  if (s.zFreeze || s.fillScreen || s.projType == GX_ORTHOGRAPHIC || s.vtxDesc[GX_VA_POS] != GX_INDEX16 ||
      s.vtxDesc[GX_VA_PNMTXIDX] != GX_NONE || (h.xfReg & 3u) || row >= 60u || row / 3u == s.currentPnMtx ||
      calc_vtx_size(fmt) != 8 || (s.vtxDesc[GX_VA_NRM] != GX_NONE && s.vtxFmts[fmt].attrs[GX_VA_NRM].cnt != GX_NRM_XYZ) ||
      reads_nbt_cache(fmt) || rlnxNativeSceneActive()) return 0;
  // The matrix is entry row / 3 of the pool whatever the remainder: copy_xf_data and the shader both drop it (Hoth: row 25).
  // every attribute must use the tile's index
  const u32 mask = indexed_attr_mask(s);
  for (int i = GX_VA_POS; i <= GX_VA_TEX7; ++i) {
    if (s.vtxDesc[i] != GX_NONE && s.vtxDesc[i] != GX_INDEX16) return 0;
  }
  for (int i = GX_VA_TEX0MTXIDX; i <= GX_VA_TEX7MTXIDX; ++i) if (s.vtxDesc[i] != GX_NONE) return 0;
  tp::Tile last;
  std::memcpy(&last, records + (h.tiles - 1u) * sizeof(tp::Tile), sizeof last);
  // the last strip, for the projection scale and the zfreeze reference
  u8 tail[18 * 8];
  const u32 n = tp::side(last.kind), vn = 2u * (n + 1u);
  {
    u8* p = tail;
    for (u32 col = 0; col <= n; ++col) for (u32 k = 0; k < 2; ++k)
      { const u32 v = last.first + (n - 1u + k) * last.step + col; p = tp::put32(tp::put32(p, v * 0x10001u), v * 0x10001u); }
  }
  const auto ps = widescreen_scale(fmt, tail, u16(vn), 8, GX_TRIANGLESTRIP);
  if (ps.x != s.projXScale || ps.y != s.projYScale || ps.xOffset != s.projXOffsetScale || ps.xAdd != s.projXAdd ||
      ps.yAdd != s.projYAdd) { // as draw_compiled_mesh
    s.projXScale = ps.x; s.projYScale = ps.y; s.projXOffsetScale = ps.xOffset; s.projXAdd = ps.xAdd; s.projYAdd = ps.yAdd;
    s.dirty |= DirtyUniform;
    ++s.projGen;
  }
  flush_mtx_batch();
  size_t storage = 65536 + size_t(h.tiles) * sizeof(tp::Tile);
  for (u32 m = mask; m; m &= m - 1u) {
    const auto& a = s.arrays[GX_VA_POS + __builtin_ctz(m)];
    if (!a.cachedRange.size) storage += a.size + 256;
  }
  u32 indices = 0;
  for (u32 i = 0; i < h.tiles; ++i) { tp::Tile t; std::memcpy(&t, records + i * sizeof t, sizeof t); indices += tp::index_count(t.kind); }
  if (!gfx::frame_has_room(0, size_t(indices) * 2u + 65536u, 65536u, storage)) { gfx::note_dropped_draw(); return h.groups; }
  const gfx::Range rec = gfx::push_storage_packed(records, size_t(h.tiles) * sizeof(tp::Tile));
  gfx::Range idx{};
  auto* out = reinterpret_cast<u16*>(gfx::reserve_indices(size_t(indices) * 2u, 4, idx));
  if (!out) return h.groups;
  for (u32 i = 0; i < h.tiles; ++i) {
    tp::Tile t;
    std::memcpy(&t, records + i * sizeof t, sizeof t);
    out = tp::write_indices(out, i, t.kind);
  }
  const u32 recWord = (rec.offset / 4u) | ((row / 3u) << 24);
  tp::Texture g;
  u32 first = 0, done = 0;
  u32 base = 0; // RL-NX (Stage175): where the last recorded draw starts; a part's indices count from there, not from the packet
  const u8* t = records;
  for (; done < h.groups; ++done) {
    std::memcpy(&g, groups + done * sizeof g, sizeof g);
    u32 count = 0;
    for (u32 i = 0; i < g.count; ++i) count += tp::index_count(t[i * sizeof(tp::Tile) + offsetof(tp::Tile, kind)]);
    t += g.count * sizeof(tp::Tile);
    if (done) {
      set_tile_texture(g);
      const auto& cache = sDrawCache;
      const u8 used = static_cast<u8>(cache.shaderInfo.sampledTextures.to_ulong() | cache.shaderInfo.sampledIndTextures.to_ulong());
      const u64 gen = texture::current_bind_generation();
      if ((s.dirtyTexMask & used) || cache.bindGeneration != gen) refresh_bindings(used, gen);
#ifdef AURORA_GFX_DEKO3D
      const u32 texSet = cache.bindGroups.directTexSetId;
#else
      const u32 texSet = 0;
#endif
      if (state_clean_for_cached_draw(s, cache) &&
          gfx::append_tile_part(recWord, cache.bindGroups.textureBindGroup, texSet, first - base, count)) {
        if (base) ++sTileRebased175;
        first += count;
        continue;
      }
    }
    // the first group, or one whose texture size the uniforms carry
    if (!push_gx_draw(GX_TRIANGLES, fmt, u16(h.tiles * 4u), {}, {idx.offset + first * 2u, (indices - first) * 2u}, count, recWord)) return done;
    // RL-NX (Stage175): the range covers the parts too. With the first group's alone, WebGPU left every other group out.
    base = first;
    ++sTiles173[0];
    first += count;
  }
  if (sZRefSuperseded) ++sTotals168[1];
  else { ++sTotals168[0]; note_zfreeze_reference(fmt, tail + (vn - 3u) * 8u, 8); }
  sTiles173[1] += h.tiles;
  return done;
}
#endif

void clear_draw_cache() noexcept {
#ifdef __SWITCH__
  flush_mtx_batch(); // RL-NX (Stage156): finalize any open multi-tile batch on end_frame / cache clear.
  sMtxBatch.flushedUniform = UINT32_MAX; // RL-NX (Stage156f/172)
#endif
  // RL-NX (Stage124): Keep sBindMru/sPreparedBindings/sPreparedSamplers across frames; texture.cpp invalidates on eviction.
  invalidate_frame_array_cache(); // RL-NX (Stage121)
  sDrawCache.bindGeneration = 0;
  sDrawCache.uniformRange = {};
  sDrawCache.fogRange = {};
  sDrawCache.hasFogRange = false;
}

void invalidate_array_upload_cache() noexcept { invalidate_frame_array_cache(); } // RL-NX (Stage121)

} // namespace aurora::gx::fifo
// RL-NX (Stage148): perfmon_switch.cpp reads the mesh reuse totals.
extern "C" void rlnxMeshReuseTotals(uint64_t* out) {
  out[0]=aurora::gx::fifo::sMeshReuseHits.load(std::memory_order_relaxed);
  out[1]=aurora::gx::fifo::sMeshReuseMisses.load(std::memory_order_relaxed);
  out[2]=aurora::gx::fifo::sMeshReuseBytes.load(std::memory_order_relaxed);
}
// RL-NX (Stage156c): perfmon_switch.cpp reads the mtxBatch156 counters ([pm-156]).
extern "C" void rlnxMtxBatchTotals(uint64_t* out) {
#ifdef __SWITCH__
  std::memcpy(out, aurora::gx::fifo::sBatch156, sizeof(aurora::gx::fifo::sBatch156));
}
// RL-NX (Stage173): [pm-173] tile draws, tiles in them, tiles drawn as strips instead
extern "C" void rlnxTileTotals(uint64_t* out) {
#ifdef __SWITCH__
  std::memcpy(out, aurora::gx::fifo::sTiles173, sizeof(aurora::gx::fifo::sTiles173));
#endif
}
extern "C" uint64_t rlnxTileRebased() { // RL-NX (Stage175): [pm-175] tile_rebased
#ifdef __SWITCH__
  return aurora::gx::fifo::sTileRebased175;
#else
  return 0;
#endif
}
// RL-NX (Stage173): [pm-173] growing arrays
extern "C" void rlnxGrowingTotals(uint64_t* out) {
#ifdef __SWITCH__
  std::memcpy(out, aurora::gx::fifo::sGrowing173, sizeof(aurora::gx::fifo::sGrowing173));
#endif
}
// RL-NX (Stage186): [pm-186]
extern "C" void rlnxPieceTotals(uint64_t* out) {
#ifdef __SWITCH__
  std::memcpy(out, aurora::gx::fifo::sPieces186, sizeof(aurora::gx::fifo::sPieces186));
#endif
}
// RL-NX (Stage172): [pm-172]
extern "C" void rlnxTables172(uint64_t* out) {
  std::memcpy(out, aurora::gx::fifo::sBatch172, sizeof(aurora::gx::fifo::sBatch172));
}
// RL-NX (Stage175): [pm-175] BP, CP, XF writes dropped on the bridge, failed checks; pipeline states, repeated ones, uniforms
extern "C" void rlnxTotals175(uint64_t* out) {
  aurora::gx::native::dropped175(out);
  std::memcpy(out + 4, aurora::gx::fifo::sTotals175, sizeof(aurora::gx::fifo::sTotals175));
}
// RL-NX (Stage168): [pm-168]
extern "C" void rlnxTotals168(uint64_t* out) {
  std::memcpy(out, aurora::gx::fifo::sTotals168, sizeof(aurora::gx::fifo::sTotals168));
#else
  std::memset(out, 0, 10 * sizeof(uint64_t));
#endif
}

// RL-NX: Stage71 all mutable decoded GX state and recording belong to the translator thread.
// GPU resource/uniform/geometry preparation reuses the tested implementation directly, not its byte decoder.
namespace {
std::atomic<void(*)()> sTranslatorSync{nullptr}; // RL-NX: Stage71 drained external-owner handoff.
std::atomic<bool> sTranslatorWanted{false},sTranslatorActive{false},sTranslatorBooted{false};
// RL-NX: Stage73 requested and effective scheduler modes never change ownership mid-frame.
std::atomic<bool> sScheduledWanted{false},sScheduledActive{false};
std::atomic<uint64_t> sTranslatorPublished[8]{};
uint64_t sTranslatorTotals[8]{};
void translatorNote(unsigned i, uint32_t count=1) {
 sTranslatorTotals[i]+=count;
 static uint32_t n=0;
 const bool publish=(n&255)+count>=256;
 n+=count;
 if(publish)for(unsigned j=1;j<8;++j)sTranslatorPublished[j].store(sTranslatorTotals[j],std::memory_order_relaxed);
}
}
extern "C" void rlnxGxTranslatorSet(int on) {
 sTranslatorWanted.store(on!=0,std::memory_order_relaxed);
 aurora::Module{"gx-translator"}.info("GX TRANSLATOR requested {}{} (R2_GX_TRANSLATOR)",on?"on":"off",sTranslatorBooted.load()?"; restart to apply":"");
}
extern "C" int rlnxGxTranslatorOn(){return sTranslatorWanted.load(std::memory_order_relaxed);}
extern "C" int rlnxGxTranslatorActive(){return sTranslatorActive.load(std::memory_order_relaxed);}
extern "C" void rlnxGxScheduledSet(int on){
 sScheduledWanted.store(on!=0,std::memory_order_relaxed);
 aurora::Module{"gx-translator"}.info("GX SCHEDULED requested {}{}",on?"on":"off",sTranslatorBooted.load()?"; restart to apply":"");
}
extern "C" int rlnxGxScheduledOn(){return sScheduledWanted.load(std::memory_order_relaxed);}
extern "C" int rlnxGxScheduledActive(){return sScheduledActive.load(std::memory_order_relaxed);}
extern "C" void rlnxGxTranslatorBoot(){
 sTranslatorActive.store(sTranslatorWanted.load(std::memory_order_relaxed),std::memory_order_relaxed);
 sScheduledActive.store(rlnxGxTranslatorActive()&&rlnxGxScheduledOn(),std::memory_order_relaxed); // RL-NX: Stage73.
 sTranslatorBooted.store(true,std::memory_order_relaxed);
 aurora::Module{"gx-translator"}.info("GX SCHEDULED active {}: typed preparation jobs, ordered async frame boundaries",rlnxGxScheduledActive()?"on":"off");
 aurora::Module{"gx-translator"}.info("GX TRANSLATOR active {}: {}",rlnxGxTranslatorActive()?"on":"off",rlnxGxScheduledActive()?"game -> original snapshots -> translator -> typed preparation jobs -> native render packets":"game -> original snapshots -> single translator/preparation -> native render packets"); // RL-NX: Stage73 mode-specific ownership.
}
extern "C" void rlnxGxTranslatorTotals(uint64_t* out){
 out[0]=aurora::gx::native::detail::sSourceCommandsPub.load(std::memory_order_relaxed);
 for(unsigned i=1;i<8;++i)out[i]=sTranslatorPublished[i].load(std::memory_order_relaxed);
}
namespace aurora::gx::native {
namespace detail {
uint64_t sSourceCommands{0};
std::atomic<uint64_t> sSourceCommandsPub{0};
}
static constexpr Module Log{"gx-translator"}; // RL-NX: Stage71 invariant diagnostics.
void install_sync(void(*sync)()){sTranslatorSync.store(sync,std::memory_order_release);}
// RL-NX: Stage73 consumer callbacks must never wait for their upstream producer or themselves.
void synchronize(){if(fifo::native_owner())return;if(auto sync=sTranslatorSync.load(std::memory_order_acquire))sync();if(rlnxGxScheduledActive())fifo::drain();}
void source_commands(uint32_t count){detail::sSourceCommands+=count;detail::sSourceCommandsPub.store(detail::sSourceCommands,std::memory_order_relaxed);} // RL-NX: Stage75 bulk source accounting.
void violation(bool decode){
 const unsigned i=decode?7:6;++sTranslatorTotals[i];sTranslatorPublished[i].store(sTranslatorTotals[i],std::memory_order_relaxed);
 FATAL("GX TRANSLATOR invariant: legacy {} reached",decode?"decoder":"rewritten FIFO writer");
}
namespace immediate { // RL-NX: Stage73 sole preparation-owner implementations.
void bp(uint32_t v){if(v>>24==0x52)translatorNote(5);fifo::handle_bp(v);if(v>>24==GX_BP_REG_DRAWDONE)fifo::notify_draw_done();}
void cp(uint8_t reg,uint32_t v){fifo::handle_cp(reg,v);}
void xf(uint16_t addr,std::span<const uint8_t> words){fifo::handle_xf(addr,words);}
#ifdef __SWITCH__
// RL-NX (Stage189): a strip of a ground block drawn again for a shadow (the game thread marks those blocks with BP 7D,
// hle_hot_culling.cpp): only the part under the shadow picture is drawn, see shadow_cut.hpp. False: draw it as it is.
static uint64_t sTotals189[4]{}; // strips, of them not drawn, vertices, of them drawn
static bool draw_shadow_strip189(uint16_t count,std::span<const uint8_t> vertices){
 namespace cut=rlnx::shadowcut;
 const auto& s=g_gxState;const auto& a=s.arrays[GX_VA_POS];const auto& pf=s.vtxFmts[0].attrs[GX_VA_POS];
 // three 16-bit indices: position, normal, colour; the picture projected twice from the camera position, clamped; alpha blended
 if(count<3||count>256||vertices.size()!=size_t(count)*6||s.vtxDesc[GX_VA_POS]!=GX_INDEX16||s.vtxDesc[GX_VA_NRM]!=GX_INDEX16||
    s.vtxDesc[GX_VA_CLR0]!=GX_INDEX16||s.vtxFmts[0].attrs[GX_VA_NRM].cnt!=GX_NRM_XYZ||pf.cnt!=GX_POS_XYZ||pf.type!=GX_S16||a.le||!a.data||
    s.currentPnMtx!=0||s.numTexGens!=2||s.blendMode!=GX_BM_BLEND||s.blendFacSrc!=GX_BL_SRCALPHA||s.blendFacDst!=GX_BL_INVSRCALPHA||
    s.zFreeze)return false;
 for(int i=0;i<2;++i){const auto& t=s.tcgs[i];
  if(t.type!=GX_TG_MTX3x4||t.src!=GX_TG_POS||u32(t.mtx)!=0||t.normalize||u32(t.postMtx)!=(i?88u:85u))return false;}
 const auto& tex=s.loadedTextures[0];if(tex.wrap_s()!=GX_CLAMP||tex.wrap_t()!=GX_CLAMP)return false;
 struct Key{Mat3x4<float> camera,first,second;u32 frac;};
 static Key key{};static cut::Projection p{}; // graphics thread only
 const auto &camera=s.pnMtx[0].pos,&first=s.ptTexMtxs[7],&second=s.ptTexMtxs[8];
 if(key.frac!=pf.frac+1u||std::memcmp(&key.camera,&camera,48)||std::memcmp(&key.first,&first,48)||std::memcmp(&key.second,&second,48)){
  std::memcpy(&key.camera,&camera,48);std::memcpy(&key.first,&first,48);std::memcpy(&key.second,&second,48);key.frac=pf.frac+1u;
  float m[3][12];std::memcpy(m[0],&camera,48);std::memcpy(m[1],&first,48);std::memcpy(m[2],&second,48);
  p=cut::compose(m[0],m[1],m[2],1.f/float(1u<<(pf.frac&31u)));
 }
 if(!p.ok)return false;
 const u8* const v=vertices.data();u32 lo=65535u,hi=0;
 for(u32 i=0;i<count;++i){const u32 n=(u32(v[i*6])<<8)|v[i*6+1];lo=std::min(lo,n);hi=std::max(hi,n);}
 if(a.stride<6||size_t(hi)*a.stride+6u>a.size)return false;
 const u8* const base=static_cast<const u8*>(a.data);
 rlnxTerrainWait(base+size_t(lo)*a.stride,size_t(hi-lo)*a.stride+6u); // the ground's vertices are built by jobs (Stage173)
 u8 codes[256];
 for(u32 i=0;i<count;++i){const u8* q=base+size_t((u32(v[i*6])<<8)|v[i*6+1])*a.stride;
  const auto at=[&](u32 o){return float(s16((u32(q[o])<<8)|q[o+1]));};
  codes[i]=u8(cut::outside(p,at(0),at(2),at(4)));}
 cut::Run run=cut::touched(codes,count);
#if defined(RL_NX_PCTEST)
 // R2_SHADOW_PAINT=1: every pixel the cut leaves out although the shadow would change it (alpha above 0) is painted magenta;
 // =2: those of the part that is drawn, the control. Must be none and many.
 static const int paint=[]{const char* e=std::getenv("R2_SHADOW_PAINT");return e?std::atoi(e):0;}();
 if(paint){
  auto& g=g_gxState;const auto cull=g.cullMode;const auto alpha=g.alphaCompare;const auto blend=g.blendMode;const auto regs=g.colorRegs;
  g.cullMode=GX_CULL_NONE;g.blendMode=GX_BM_NONE;g.alphaCompare={GX_GREATER,0,GX_AOP_AND,GX_ALWAYS,0};
  for(auto& r:g.colorRegs){r[0]=1.f;r[1]=0.f;r[2]=1.f;}
  g.dirty|=DirtyPipeline|DirtyUniform;
  const auto part=[&](u32 from,u32 n){if(n<3)return;ByteReader r{vertices.subspan(size_t(from)*6u,size_t(n)*6u)};
   fifo::draw_prim(GX_TRIANGLESTRIP,static_cast<GXVtxFmt>(0),u16(n),r);};
  if(paint==2)part(run.first,run.count);
  else if(!run.count)part(0,count);
  else{part(0,run.first?run.first+2u:0u);part(run.first+run.count-2u,count-(run.first+run.count-2u));}
  g.cullMode=cull;g.alphaCompare=alpha;g.blendMode=blend;g.colorRegs=regs;g.dirty|=DirtyPipeline|DirtyUniform;
  ++sTotals189[0];sTotals189[2]+=count;sTotals189[3]+=run.count;return true;
 }
#endif
 ++sTotals189[0];sTotals189[2]+=count;sTotals189[3]+=run.count;
 if(run.count!=count&&!fifo::sRefSuperseded&&!fifo::sZRefSuperseded) // as draw_prim: the strip's last triangle, drawn or not
  fifo::note_zfreeze_reference(static_cast<GXVtxFmt>(0),v+(count-3u)*6u,6u);
 if(!run.count){++sTotals189[1];return true;}
 // the reference triangle above stands: the shorter strip must not replace it
 const bool was=fifo::sZRefSuperseded;if(run.count!=count)fifo::sZRefSuperseded=true;
 ByteReader reader{vertices.subspan(size_t(run.first)*6u,size_t(run.count)*6u)};
 fifo::draw_prim(GX_TRIANGLESTRIP,static_cast<GXVtxFmt>(0),u16(run.count),reader);
 fifo::sZRefSuperseded=was;
 return true;
}
#endif
void draw(uint8_t op,uint16_t count,std::span<const uint8_t> vertices){
#ifdef __SWITCH__
 if((g_gxState.bpRegCache[0x7D]&1u)&&op==0x98u&&draw_shadow_strip189(count,vertices)){translatorNote(1);return;} // RL-NX (Stage189)
#endif
 static bool once=false;if(!once){once=true;Module{"gx-translator"}.info("GX TRANSLATOR draw executed: no rewritten FIFO, no Aurora command decoder");}
 translatorNote(1);ByteReader reader{vertices};
 fifo::draw_prim(static_cast<GXPrimitive>(op&GX_OPCODE_MASK),static_cast<GXVtxFmt>(op&7),count,reader);
 AURORA_ASSERT(reader.empty(),"native draw did not consume its original vertex span");
}
#ifdef __SWITCH__
void totals189(uint64_t* out){std::memcpy(out,sTotals189,sizeof(sTotals189));} // RL-NX (Stage189): [pm-189]
#endif
// RL-NX: Stage71 input fields are already decoded by the translator; no command interpreter here.
void indexed_xf(uint32_t slot,uint32_t index,uint16_t dst,uint16_t count){
 AURORA_ASSERT(slot>=12&&slot<16,"native indexed XF slot");const auto& a=g_gxState.arrays[GX_VA_POS+slot];
 const u32 offset=index*a.stride;AURORA_ASSERT(a.data&&offset<=a.size&&u32(count)*4<=a.size-offset,"native indexed XF bounds");
 fifo::copy_xf_data(dst,static_cast<const u8*>(a.data)+offset,count,a.le?std::endian::little:std::endian::big);
}
void invalidate_vertices(){for(auto& a:g_gxState.arrays)a.cachedRange={};fifo::invalidate_array_upload_cache();g_gxState.dirty|=DirtyImmediates;}
void array(uint32_t n,const void* data,uint32_t size,bool le){translatorNote(2);AURORA_ASSERT(n<16,"native array slot");fifo::apply_array(n+GX_VA_POS,const_cast<void*>(data),size,le);}
void texture(uint8_t texMapId,const void* newData,uint32_t newWidth,uint32_t newHeight,uint32_t newFormat,uint32_t newTlut,bool mips,uint32_t newTexObjId,uint32_t newTexDataVersion){
 translatorNote(3);AURORA_ASSERT(texMapId<MaxTextures,"native texture slot");auto& slot=g_gxState.loadedTextures[texMapId];
 const u8 newFlags=(slot.flags&~0x81u)|(mips?1u:0u);
 if(slot.data!=newData||slot.mWidth!=newWidth||slot.mHeight!=newHeight||slot.mFormat!=newFormat||slot.tlut!=newTlut||slot.flags!=newFlags||slot.texObjId!=newTexObjId||slot.texDataVersion!=newTexDataVersion){
  slot.data=newData;slot.mWidth=newWidth;slot.mHeight=newHeight;slot.mFormat=newFormat;slot.tlut=static_cast<GXTlut>(newTlut);slot.flags=newFlags;slot.texObjId=newTexObjId;slot.texDataVersion=newTexDataVersion;g_gxState.dirty|=DirtyTextures;g_gxState.dirtyTexMask|=static_cast<u8>(1u<<texMapId); // RL-NX (Stage152)
 }
}
void tlut(uint8_t idx,const void* data,uint32_t format,uint16_t entries,uint32_t id,uint32_t version){
 translatorNote(4);AURORA_ASSERT(idx<MaxTluts,"native TLUT slot");auto& slot=g_gxState.loadedTluts[idx];const u8 flags=slot.flags&~0x80u;
 if(slot.data!=data||slot.format!=format||slot.numEntries!=entries||slot.tlutObjId!=id||slot.tlutDataVersion!=version||slot.flags!=flags){
  if(slot.tlutObjId!=id||slot.tlutDataVersion!=version)gx::texture::invalidate_bindings();
  slot.data=data;slot.format=static_cast<GXTlutFmt>(format);slot.numEntries=entries;slot.tlutObjId=id;slot.tlutDataVersion=version;slot.flags=flags;g_gxState.dirty|=DirtyTextures;g_gxState.dirtyTexMask=0xFFu; // RL-NX (Stage152)
 }
}
void texture_pointer(uint8_t idx,const void* data){AURORA_ASSERT(idx<MaxTextures,"native texture slot");auto& slot=g_gxState.loadedTextures[idx];if(slot.data!=data){slot.data=data;slot.texObjId=0;slot.texDataVersion=0;g_gxState.dirty|=DirtyTextures;g_gxState.dirtyTexMask|=static_cast<u8>(1u<<idx);}} // RL-NX (Stage152)
void copy_source(int32_t x,int32_t y,int32_t w,int32_t h,bool display){if(display)g_gxState.dispCopySrc={x,y,w,h};else g_gxState.texCopySrc={x,y,w,h};}
void copy_destination(uint32_t w,uint32_t h,uint32_t fmt,bool half){g_gxState.texCopyDstWidth=w;g_gxState.texCopyDstHeight=h;g_gxState.texCopyFmt=static_cast<GXTexFmt>(fmt);g_gxState.texCopyDstWide=true;}
void copy_pointer(const void* p){g_gxState.texCopyDest=p;}
void display_destination(int32_t y,uint32_t h){g_gxState.dispCopyDstY=y;g_gxState.xfbHeight=h;}
void screen_space(bool on){if(on!=g_gxState.screenSpace2D){g_gxState.screenSpace2D=on;g_gxState.dirty|=DirtyUniform;}}
void fill_screen(bool on,float x,float y){if(on!=g_gxState.fillScreen||x!=g_gxState.fillShiftX||y!=g_gxState.fillShiftY){g_gxState.fillScreen=on;g_gxState.fillShiftX=x;g_gxState.fillShiftY=y;g_gxState.dirty|=DirtyUniform;}}
void viewport(float x,float y,float w,float h,float nearZ,float farZ){
#ifdef __SWITCH__
  fifo::flush_mtx_batch(); // RL-NX (Stage156)
#endif
  set_render_viewport({x,y,w,h,nearZ,farZ});}
void scissor(int32_t x,int32_t y,int32_t w,int32_t h){
#ifdef __SWITCH__
  fifo::flush_mtx_batch(); // RL-NX (Stage156)
#endif
  set_render_scissor({x,y,w,h});}
void projection(const float* values){for(int r=0;r<4;++r)for(int c=0;c<4;++c)g_gxState.proj[r][c]=values[r*4+c];for(u32 reg=0x20;reg<=0x26;++reg)g_gxState.xfRegValid.reset(reg);g_gxState.dirty|=DirtyUniform;++g_gxState.projGen;} // RL-NX (Stage129):
void polygon_offset(float a,float b,float c,float d,float e){auto& s=g_gxState;if(s.frontOffset!=a||s.frontScale!=b||s.backOffset!=c||s.backScale!=d||s.clamp!=e){s.frontOffset=a;s.frontScale=b;s.backOffset=c;s.backScale=d;s.clamp=e;s.dirty|=DirtyPipeline;}}
void draws_blocking(bool v){if(v!=g_gxState.drawsBlocking){g_gxState.drawsBlocking=v;g_gxState.dirty|=DirtyPipeline;}}
void clear(uint8_t flags,int32_t x,int32_t y,int32_t w,int32_t h,uint8_t r,uint8_t g,uint8_t b,uint8_t a,uint32_t z){
#ifdef __SWITCH__
  fifo::flush_mtx_batch(); // RL-NX (Stage156)
#endif
  clear_efb({x,y,w,h},flags&8,flags&1,flags&2,flags&4,GXColor{r,g,b,a},z);}
void offscreen(uint32_t w,uint32_t h,bool begin){
#ifdef __SWITCH__
  fifo::flush_mtx_batch(); // RL-NX (Stage156)
#endif
  if(begin)gfx::begin_offscreen(w,h);else gfx::end_offscreen();}
void destroy(uint32_t kind,uint64_t v){if(kind==0)evict_texture_object(uint32_t(v));else if(kind==1)evict_tlut_object(uint32_t(v));else evict_copy_texture(reinterpret_cast<const void*>(v));}
void debug(uint32_t kind,const char* p,uint32_t size){
#if defined(RL_NX_PCTEST) // RL-NX (Stage175): R2_TILE_CHECK: the terrain tile drawn last: its texture and its matrix
  if(kind==99){
    struct { const void* data; u32 tx,ty,xy,frame; } q;std::memcpy(&q,p,sizeof q);
    static uint64_t checked=0,badLoaded=0,badBound=0,badMtx=0;++checked;
    const auto& l=g_gxState.loadedTextures[0];const auto& b=g_gxState.textures[0];
    if(l.data!=q.data&&++badLoaded<=100)Log.warn("tilecheck: frame {} tile {},{} loaded texture differs",q.frame,q.xy&0xFFFF,q.xy>>16);
    if((b.texObj.data!=q.data||b.texObj.texObjId!=l.texObjId)&&++badBound<=100)Log.warn("tilecheck: frame {} tile {},{} bound texture differs (object {} loaded {})",q.frame,q.xy&0xFFFF,q.xy>>16,b.texObj.texObjId,l.texObjId);
    uint32_t at=99;const auto scan=[&](const void* m,uint32_t i){uint32_t w[12];std::memcpy(w,m,48);if(w[3]==q.tx&&w[7]==q.ty)at=i;};
    for(uint32_t i=0;i<MaxPnMtx;++i)scan(&g_gxState.pnMtx[i].pos,i);
    for(uint32_t i=0;i<MaxTexMtx;++i)scan(&g_gxState.texMtxs[i],100+i);
    static uint32_t usual=99;
    if(at!=usual){if(at!=99&&usual==99){usual=at;Log.warn("tilecheck: matrix is number {}",at);}
      if(++badMtx<=100){uint32_t w[12]{};if(usual<MaxPnMtx)std::memcpy(w,&g_gxState.pnMtx[usual].pos,48);Log.warn("tilecheck: frame {} tile {},{} matrix differs: wants {:08X} {:08X}, matrix has {:08X} {:08X} {:08X}",q.frame,q.xy&0xFFFF,q.xy>>16,q.tx,q.ty,w[3],w[7],w[11]);}}
    if(!(checked&0x3FFFF))Log.warn("tilecheck: {} tiles: loaded wrong {}, bound wrong {}, matrix wrong {}",checked,badLoaded,badBound,badMtx);
    return;
  }
#endif
#ifdef __SWITCH__
  fifo::flush_mtx_batch(); // RL-NX (Stage161c)
#endif
  if(kind==0)gfx::push_debug_group(std::string(p,size));else if(kind==1)pop_debug_group();else gfx::insert_debug_marker(std::string(p,size));}
void draw_sized(uint8_t op,std::span<const uint8_t> vertices){if(vertices.empty())return;auto fmt=static_cast<GXVtxFmt>(op&7);const u32 stride=g_gxState.lastVtxFmt==fmt?g_gxState.lastVtxSize:fifo::calc_vtx_size(fmt);AURORA_ASSERT(stride&&vertices.size()%stride==0&&vertices.size()/stride<=0xffff,"native sized draw");draw(op,uint16_t(vertices.size()/stride),vertices);}
void draw_indexed(uint8_t op,uint16_t count,std::span<const uint8_t> indices,std::span<const uint8_t> vertices){
 AURORA_ASSERT((op&GX_OPCODE_MASK)==GX_TRIANGLES&&indices.size()%2==0,"native indexed draw");
 const auto fmt=static_cast<GXVtxFmt>(op&7);const u32 stride=g_gxState.lastVtxFmt==fmt?g_gxState.lastVtxSize:fifo::calc_vtx_size(fmt);
 AURORA_ASSERT(vertices.size()==u32(count)*stride,"native indexed vertex span"); // RL-NX: Stage71 never expose a partial vertex block.
#ifdef __SWITCH__
 fifo::flush_mtx_batch(); // RL-NX (Stage172): before the new data; afterwards the open batch is no longer the last draw and lost its table
#endif
 const auto idx=gfx::push_indices(indices.data(),indices.size(),4);const auto vert=gfx::push_verts(vertices.data(),vertices.size(),4);
 fifo::flush_nbt(); // RL-NX (Stage168): this path does not ask reads_nbt_cache
 if(!indices.empty())fifo::push_gx_draw(GX_TRIANGLES,static_cast<GXVtxFmt>(op&7),count,vert,idx,indices.size()/2);
}
} // namespace immediate
// RL-NX: Stage73 compile-time typed jobs; no operation tag switch or GX interpretation.
// RL-NX: Stage73 adjacent BP commits share one typed job and one capture, not one allocation/call each.
// RL-NX (Stage133): Unified compact state-command batch buffer (BP + CP + XF + INDX_XF + INV_VTX + ARRAY + TEXTURE).
// Replaces BP-only sPendingBp[128] so state setup before a draw submits ONE NativeJob instead of 5-10 separate jobs,
// eliminating flush_pending() churn on R5 and indirect function-pointer dispatch per state op on R1.
#ifdef __SWITCH__
static void replay_grid141(const uint8_t* p,uint32_t rows,uint32_t vertices,bool refSuperseded=false) {
    fifo::sZRefSuperseded=refSuperseded; // RL-NX (Stage168)
    unsigned left=rows, remaining=vertices;
    while (left) {
      if (fifo::append_grid(p,left,remaining)) {
        translatorNote(1,left);
        s136::note138(s136::Bulk,left);
        break;
      }
      const unsigned n=p[2];
      // First dirty strip needs full state construction. Specialize the
      // primitive and format while sharing projection, depth and buffer checks.
      translatorNote(1);
      ByteReader reader{std::span<const uint8_t>{p+3,n*8}};
      // RL-NX (Stage167): the next strip of this grid (same state and format) records its own reference triangle,
      // through append_grid or draw_prim, before anything can read this one.
      fifo::sRefSuperseded=left>1 && p[3+n*8+2]>=3u;
      fifo::draw_prim<true>(GX_TRIANGLESTRIP,static_cast<GXVtxFmt>(0),n,reader);
      fifo::sRefSuperseded=false;
      AURORA_ASSERT(reader.empty(),"grid strip size mismatch");
      s136::note138(s136::Replay);
      p+=3+n*8;
      remaining-=n;
      --left;
    }
    fifo::sZRefSuperseded=false; // RL-NX (Stage168)
 }
#endif
#ifdef __SWITCH__
// RL-NX (Stage173): a tile packet from the bridge: header, a Texture per group, tiles.
static void replay_tiles173(const uint8_t* p, bool refSuperseded) {
  namespace tp = rlnx::tiles;
  tp::Header h;
  std::memcpy(&h, p, sizeof h);
  const uint8_t* const groups = p + sizeof h;
  const uint8_t* t = groups + h.groups * sizeof(tp::Texture);
  fifo::sZRefSuperseded = refSuperseded;
  const uint32_t drawn = g_gxState.cullMode != GX_CULL_ALL ? fifo::draw_tiles(h, groups, t) : 0u;
  fifo::sZRefSuperseded = false;
  if (drawn == h.groups) return;
  uint32_t left = h.tiles;
  for (uint32_t k = 0; k < h.groups; ++k) {
    tp::Texture g;
    std::memcpy(&g, groups + k * sizeof g, sizeof g);
    left -= g.count;
    if (k < drawn) { t += g.count * sizeof(tp::Tile); continue; }
    if (k) fifo::set_tile_texture(g);
    fifo::sTiles173[2] += g.count;
    for (uint32_t i = 0; i < g.count; ++i, t += sizeof(tp::Tile)) {
      tp::Tile tile;
      std::memcpy(&tile, t, sizeof tile);
      uint8_t buf[tp::kMaxExpanded];
      tp::write_matrix(buf, h, tile);
      immediate::xf(uint16_t(h.xfReg), {buf + 5, 32});
      tp::write_strips(buf, tile);
      replay_grid141(buf, tp::side(tile.kind), tp::vertices(tile.kind), refSuperseded && !left && i + 1u == g.count);
    }
  }
}
#endif
namespace {
constexpr uint32_t kPendingStateCap = 8192u;
alignas(8) uint8_t sPendingState[kPendingStateCap];
uint32_t sPendingStateBytes = 0;

// RL-NX (Stage168): the reference triangle (note_zfreeze_reference) of a draw is dead when a later triangle draw replaces
// it before zfreeze can be on. The bridge sees every command in order, so it marks such a draw in its own record.
// zfreeze turns on only by a BP 0 write with bit 19 set (regs.cpp), so that write is the only barrier: a masked write can
// only keep the old value, which is off for every draw that records a reference.
constexpr uint32_t kRefSupersededBit = 0x80000000u; // in a kTagDraw/kTagGrid record's size word (sizes are <= 384)
uint32_t sPendingRef = 0; // offset + 1 of the last draw record in sPendingState that will record a reference, or 0

// The draw replaces the reference triangle whenever zfreeze is off: a triangle class with one whole primitive
// (draw_prim: trunc_vtx_count, minVerts). Quads need four vertices here; draw_prim is laxer.
inline bool replaces_reference(uint32_t op, uint32_t count) noexcept {
  const uint32_t prim = op & 0xF8u;
  return count >= 4u && (prim == 0x80u || prim == 0x90u || prim == 0x98u || prim == 0xA0u);
}
inline void mark_reference() noexcept {
  if (!sPendingRef) return;
  uint8_t* const sizeWord = sPendingState + (sPendingRef - 1u) + 4u;
  uint32_t v;
  std::memcpy(&v, sizeWord, 4);
  v |= kRefSupersededBit;
  std::memcpy(sizeWord, &v, 4);
  sPendingRef = 0;
}

enum PendingTag : uint8_t {
  kTagBp = 1,
  kTagCp = 2,
  kTagXf = 3,
  kTagIndxXf = 4,
  kTagInvVtx = 5,
  kTagArray = 6,
  kTagTexture = 7,
  kTagDraw = 8,
  kTagGrid = 9,
  kTagTiles = 10, // RL-NX (Stage173)
  kTagCheck = 11, // RL-NX (Stage175): R2_STATE_VERIFY, a write the bridge would have dropped
};

// RL-NX (Stage175): the register values the graphics thread will hold once it has applied everything sent so far. About 60% of
// the register writes repeat the value already there; the graphics thread read each one from the other core's cache only to
// reject it. The bridge sees all writes in order, so it can reject them itself.
// The graphics thread's own caches (regs.cpp) are changed only by these writes. Registers it also resets on the side (BP 0,
// CP 30, XF 9/18/3F and the viewport and projection block) or always handles are never held back.
// RL-NX (Stage190): the table and its rules moved to native_translator.hpp, so the bridge can turn a repeat away before unpacking it.
using detail::sSent;
using detail::sDropped175;
using detail::kKnown175;
using detail::holds_bp;
using detail::holds_cp;
using detail::holds_xf;
static_assert(XfRegCount == detail::kXfRegs190);
const bool sDropOn175 = [] { const char* e = std::getenv("R2_STATE_DROP"); return !e || *e != '0'; }();
const bool sVerify175 = [] { const char* e = std::getenv("R2_STATE_VERIFY"); return e && *e && *e != '0'; }();
void check_dropped(uint32_t kind, uint32_t reg, uint32_t v);
} // namespace
// RL-NX (Stage190)
namespace detail {
SentState sSent;
uint64_t sDropped175[4]{};
const bool sRepeatLive = [] { // read from the environment again: the order of the constants above is not relied on
  const char* off = std::getenv("R2_STATE_DROP");
  const char* verify = std::getenv("R2_STATE_VERIFY");
  return !(off && *off == '0') && !(verify && *verify && *verify != '0');
}();
uint32_t pending_bytes() noexcept { return sPendingStateBytes; }
} // namespace detail

// RL-NX (Stage140): both standalone barriers and fused draws decode the
// same immutable state bytes on the FIFO owner.
static void apply_pending(const uint8_t* p, uint32_t totalBytes) {
#ifdef __SWITCH__
  s136::note138(s136::PackedBlocks);
#endif
  const uint8_t* end = p + totalBytes;
  while (p < end) {
    uint32_t hdr;
    std::memcpy(&hdr, p, 4);
    p += 4;
    const uint8_t tag = static_cast<uint8_t>(hdr >> 24);
    switch (tag) {
#ifdef __SWITCH__
    case kTagTiles:
    case kTagGrid:
    case kTagDraw: {
      uint32_t size;
      std::memcpy(&size,p,4);
      p+=4;
      const bool zSuperseded=(size&kRefSupersededBit)!=0; // RL-NX (Stage168)
      size&=~kRefSupersededBit;
      const uint8_t* const after=p+((size+3u)&~3u);
      __builtin_prefetch(after+64,0,3); // RL-NX (Stage167): written by the bridge core, cold here
      if (tag==kTagTiles) replay_tiles173(p,zSuperseded); // RL-NX (Stage173)
      else if (tag==kTagGrid) replay_grid141(p,(hdr>>16)&255,hdr&65535,zSuperseded);
      else {
        // RL-NX (Stage167): the next record is a triangle draw of the same format with at least one whole
        // primitive: it records its own reference before any reader, so this draw's copy is dead work.
        bool superseded=false;
        if (after+8<=end) {
          uint32_t nh;
          std::memcpy(&nh,after,4);
          const uint32_t nop=(nh>>16)&255u, prim=nop&0xF8u;
          superseded=(nh>>24)==kTagDraw && (nop&7u)==((hdr>>16)&7u) && (nh&65535u)>=4u &&
                     (prim==0x80u||prim==0x90u||prim==0x98u||prim==0xA0u);
        }
        fifo::sRefSuperseded=superseded;
        fifo::sZRefSuperseded=zSuperseded; // RL-NX (Stage168)
        immediate::draw(uint8_t(hdr>>16),uint16_t(hdr),{p,size});
        fifo::sRefSuperseded=false;
        fifo::sZRefSuperseded=false;
      }
      p=after;
      break;
    }
#endif
    case kTagBp: {
      uint32_t v;
      std::memcpy(&v, p, 4);
      p += 4;
      ++fifo::sTotals168[2]; // RL-NX (Stage168)
      // RL-NX (Stage162): Inline BP 0xFE mask + redundant-register fast-reject skips cross-TU handle_bp().
      // Preserves BP 0xFE mask consumption, BP 0x66, 0x52 (EFB copy), 0x65 (TLUT), and 0x45 (DRAWDONE).
      const u32 regId = v >> 24;
      if (regId == 0xFEu) {
        g_gxState.bpRegCache[0xFE] = v & 0x00FFFFFFu;
      } else if (g_gxState.bpRegCache[0xFE] == 0x00FFFFFFu &&
                 regId != 0x52u && regId != 0x65u && regId != 0x45u &&
                 g_gxState.bpRegValid.test(regId) && g_gxState.bpRegCache[regId] == v) [[likely]] {
        ++fifo::sTotals168[3]; // RL-NX (Stage168)
        // Exact no-op: mask is already 0x00FFFFFF, value unchanged, not alwaysHandle/DRAWDONE.
      } else {
#ifdef __SWITCH__
        if (regId == 0x52u) fifo::flush_mtx_batch(); // RL-NX (Stage156): EFB copy may end render pass.
#endif
        immediate::bp(v);
      }
      break;
    }
    case kTagCp: {
      uint32_t v;
      std::memcpy(&v, p, 4);
      p += 4;
      ++fifo::sTotals168[6]; // RL-NX (Stage168)
      if (g_gxState.cpRegValid.test(hdr & 0xFFu) && g_gxState.cpRegCache[hdr & 0xFFu] == v) ++fifo::sTotals168[7];
      immediate::cp(static_cast<uint8_t>(hdr & 0xFFu), v);
      break;
    }
    case kTagXf: {
      const uint16_t addr = static_cast<uint16_t>(hdr & 0xFFFFu);
      uint32_t sz;
      std::memcpy(&sz, p, 4);
      p += 4;
      // RL-NX (Stage164): Inline single-word XF register unchanged-value fast-reject (skips cross-TU handle_xf()).
      bool skipped = false;
      if (addr >= 0x1000u && sz == 4u) {
        ++fifo::sTotals168[4]; // RL-NX (Stage168)
        const u32 xfAddr = u32(addr) - 0x1000u;
        if (xfAddr < XfRegCount && (xfAddr < 0x1Au || xfAddr > 0x26u) && g_gxState.xfRegValid.test(xfAddr)) {
          u32 beVal;
          std::memcpy(&beVal, p, 4);
          if (g_gxState.xfRegCache[xfAddr] == __builtin_bswap32(beVal)) [[likely]] {
            skipped = true;
            ++fifo::sTotals168[5]; // RL-NX (Stage168)
          }
        }
      }
      if (!skipped) immediate::xf(addr, {p, sz});
      p += (sz + 3u) & ~3u;
      break;
    }
    case kTagIndxXf: {
      const uint32_t slot = (hdr >> 16) & 0xFFu;
      const uint16_t dst = static_cast<uint16_t>(hdr & 0xFFFFu);
      uint32_t ic;
      std::memcpy(&ic, p, 4);
      p += 4;
      immediate::indexed_xf(slot, ic >> 16, dst, static_cast<uint16_t>(ic & 0xFFFFu));
      break;
    }
    case kTagInvVtx: {
      immediate::invalidate_vertices();
      break;
    }
    case kTagCheck: { // RL-NX (Stage175)
      uint32_t v;
      std::memcpy(&v, p, 4);
      p += 4;
      check_dropped((hdr >> 16) & 0xFFu, hdr & 0xFFFFu, v);
      break;
    }
    case kTagArray: {
      const uint32_t n = hdr & 0xFFu;
      const bool le = ((hdr >> 8) & 1u) != 0;
      uint32_t sz;
      const void* ptr;
      std::memcpy(&sz, p, 4);
      std::memcpy(&ptr, p + 4, sizeof(ptr));
      p += 4 + sizeof(ptr);
      immediate::array(n, ptr, sz, le);
      break;
    }
    case kTagTexture: {
      const uint8_t texMapId = static_cast<uint8_t>(hdr & 0xFFu);
      const bool mips = ((hdr >> 8) & 1u) != 0;
      uint32_t args[6];
      const void* ptr;
      std::memcpy(args, p, sizeof(args));
      std::memcpy(&ptr, p + sizeof(args), sizeof(ptr));
      p += sizeof(args) + sizeof(ptr);
      immediate::texture(texMapId, ptr, args[0], args[1], args[2], args[3], mips, args[4], args[5]);
      break;
    }
    default:
      break;
    }
  }
}

void flush_pending() {
  if (!sPendingStateBytes || fifo::native_owner()) return;
  const uint32_t totalBytes = sPendingStateBytes;
  sPendingStateBytes = 0;
  sPendingRef = 0; // RL-NX (Stage168)
  fifo::submit_native(
      [totalBytes](const uint8_t* p, const uint8_t*) {
        apply_pending(p,totalBytes);
      },
      {sPendingState, totalBytes});
}

// Use the existing two owned payloads. Clear the cursor before reserve:
// a slow reservation can drain and recursively publish the current stream.
template<class F>
static inline void submit_geometry(F fn, std::span<const uint8_t> data, unsigned kind) {
#ifdef __SWITCH__
  if (sPendingStateBytes && fifo::native_queue_enabled() && s136::on(s136::Stage138) &&
      data.size() <= 1024u*1024u) {
    const uint32_t n=sPendingStateBytes;
    sPendingStateBytes=0;
    sPendingRef=0; // RL-NX (Stage168)
    fifo::submit_native([fn,n](const uint8_t* state,const uint8_t* vertices) {
      apply_pending(state,n);
      fn(vertices,nullptr);
    },{sPendingState,n},data);
    s136::note138(static_cast<s136::Event138>(s136::FusedDraw+kind));
    return;
  }
#endif
  flush_pending();
  fifo::submit_native(fn,data);
}

static inline uint8_t* reserve_pending(uint32_t bytes) noexcept {
  if (sPendingStateBytes + bytes > kPendingStateCap) [[unlikely]] flush_pending();
  uint8_t* dst = sPendingState + sPendingStateBytes;
  sPendingStateBytes += bytes;
  return dst;
}

#ifdef __SWITCH__
// Stage141. Copy short geometry on the bridge into the same ordered stream
// as state. Publish/drain and all non-batchable operations flush this stream.
// Larger payloads keep the single-copy path. No borrowed CP ring pointers.
static bool pack141(PendingTag tag,uint8_t op,uint16_t count,std::span<const uint8_t> bytes) {
  // RL-NX (Stage154): raise kTagGrid inline cap to 384B (covers Hoth LOD 1 = 332B, ~129 fewer NativeJob flushes/f).
  const size_t maxBytes = (tag == kTagGrid) ? 384u : (tag == kTagTiles) ? kPendingStateCap - 8u : 128u; // RL-NX (Stage173)
  if (bytes.empty() || bytes.size()>maxBytes || !fifo::native_queue_enabled() ||
      !s136::on(s136::Stage138)) return false;
  const uint32_t n=uint32_t(bytes.size()), padded=(n+3u)&~3u;
  auto* dst=reserve_pending(8+padded);
  // RL-NX (Stage168): after reserve_pending, which may have flushed the earlier record.
  if (tag==kTagTiles || (tag==kTagGrid ? (bytes.size()>=3u && bytes[2]>=3u) : replaces_reference(op,count))) {
    mark_reference();
    sPendingRef=uint32_t(dst-sPendingState)+1u;
  }
  const uint32_t hdr=(uint32_t(tag)<<24)|(uint32_t(op)<<16)|count;
  std::memcpy(dst,&hdr,4);
  std::memcpy(dst+4,&n,4);
  std::memcpy(dst+8,bytes.data(),n);
  if (n!=padded) std::memset(dst+8+n,0,padded-n);
  if (tag!=kTagTiles) s136::note138(tag==kTagGrid?s136::PackedGrid:s136::PackedDraw);
  return true;
}
#endif

// RL-NX (Stage175): counts a dropped write, or sends it as a check.
namespace {
void check_dropped(uint32_t kind, uint32_t reg, uint32_t v) {
  const auto& s = g_gxState;
  const bool same = kind == 0 ? s.bpRegCache[0xFE] == 0x00FFFFFFu && s.bpRegValid.test(reg) && s.bpRegCache[reg] == v
                  : kind == 1 ? s.cpRegValid.test(reg) && s.cpRegCache[reg] == v
                              : s.xfRegValid.test(reg) && s.xfRegCache[reg] == v;
  if (!same && ++sDropped175[3] <= 20)
    Log.error("R2_STATE_VERIFY: dropped write {} {:02X} = {:08X} is not a repeat", kind == 0 ? "BP" : kind == 1 ? "CP" : "XF", reg, v);
}
} // namespace
static inline uint8_t* reserve_pending(uint32_t bytes) noexcept;
void dropped175(uint64_t* out) { std::memcpy(out, sDropped175, sizeof sDropped175); }
static inline void drop_repeat(uint32_t kind, uint32_t reg, uint32_t v) noexcept {
  ++sDropped175[kind];
  if (!sVerify175) [[likely]] return;
  uint8_t* dst = reserve_pending(8);
  const uint32_t hdr = (uint32_t(kTagCheck) << 24) | (kind << 16) | reg;
  std::memcpy(dst, &hdr, 4);
  std::memcpy(dst + 4, &v, 4);
}
void bp(uint32_t v) {
  if (sPendingStateBytes == 0 && !fifo::native_queue_enabled()) { sSent.forget(); immediate::bp(v); return; }
  const uint32_t reg = v >> 24;
  if (reg == 0xFEu) {
    const bool full = (v & 0x00FFFFFFu) == 0x00FFFFFFu;
    if (full && sSent.maskFull && sDropOn175) return; // no mask is waiting: nothing to cancel
    sSent.maskFull = full;
  } else {
    if (!sSent.maskFull) { // this write is merged under the mask and uses it up
      sSent.maskFull = true;
      sSent.bp[reg] = ~(reg << 24);
    } else if (holds_bp(reg)) {
      if (sSent.bp[reg] == v && sDropOn175) { drop_repeat(0, reg, v); return; }
      sSent.bp[reg] = v;
    }
  }
  if (v < 0x01000000u && (v & (1u << 19))) [[unlikely]] sPendingRef = 0; // RL-NX (Stage168): zfreeze may turn on
  uint8_t* dst = reserve_pending(8);
  const uint32_t hdr = static_cast<uint32_t>(kTagBp) << 24;
  std::memcpy(dst, &hdr, 4);
  std::memcpy(dst + 4, &v, 4);
}
void cp(uint8_t reg, uint32_t v) {
  if (sPendingStateBytes == 0 && !fifo::native_queue_enabled()) { sSent.forget(); immediate::cp(reg, v); return; }
  if (holds_cp(reg)) { // RL-NX (Stage175)
    if (sSent.cp[reg] == (kKnown175 | v) && sDropOn175) { drop_repeat(1, reg, v); return; }
    sSent.cp[reg] = kKnown175 | v;
  }
  uint8_t* dst = reserve_pending(8);
  const uint32_t hdr = (static_cast<uint32_t>(kTagCp) << 24) | reg;
  std::memcpy(dst, &hdr, 4);
  std::memcpy(dst + 4, &v, 4);
}
void xf(uint16_t addr, std::span<const uint8_t> words) {
  if (addr >= 0x1000u) { // RL-NX (Stage175)
    const uint32_t r = addr - 0x1000u;
    if (sPendingStateBytes == 0 && !fifo::native_queue_enabled()) sSent.forget();
    else if (words.size() == 4u && holds_xf(r)) {
      uint32_t v;
      std::memcpy(&v, words.data(), 4);
      v = __builtin_bswap32(v);
      if (sSent.xf[r] == (kKnown175 | v) && sDropOn175) { drop_repeat(2, r, v); return; }
      sSent.xf[r] = kKnown175 | v;
    } else for (uint32_t i = r; i < XfRegCount && i < r + words.size() / 4u; ++i) sSent.xf[i] = 0;
  }
  if (words.size() > 1024u || (sPendingStateBytes == 0 && !fifo::native_queue_enabled())) {
    flush_pending();
    fifo::submit_native([=](const uint8_t* _payload0, const uint8_t*) { immediate::xf(addr, {_payload0, words.size()}); }, words);
    return;
  }
  const uint32_t sz = static_cast<uint32_t>(words.size());
  const uint32_t padded = (sz + 3u) & ~3u;
  uint8_t* dst = reserve_pending(8u + padded);
  const uint32_t hdr = (static_cast<uint32_t>(kTagXf) << 24) | addr;
  std::memcpy(dst, &hdr, 4);
  std::memcpy(dst + 4, &sz, 4);
  if (sz) std::memcpy(dst + 8, words.data(), sz);
}
void draw(uint8_t op, uint16_t count, std::span<const uint8_t> vertices) {
#ifdef __SWITCH__
  if (pack141(kTagDraw,op,count,vertices)) return;
#endif
  if (replaces_reference(op,count)) mark_reference(); // RL-NX (Stage168)
  const auto size=vertices.size();
  submit_geometry([=](const uint8_t* p,const uint8_t*) { immediate::draw(op,count,{p,size}); },vertices,0);
}
void indexed_xf(uint32_t slot, uint32_t index, uint16_t dstAddr, uint16_t count) {
  if (index > 0xFFFFu || (sPendingStateBytes == 0 && !fifo::native_queue_enabled())) {
    flush_pending();
    fifo::submit_native([=](const uint8_t*, const uint8_t*) { immediate::indexed_xf(slot, index, dstAddr, count); });
    return;
  }
  uint8_t* dst = reserve_pending(8);
  const uint32_t hdr = (static_cast<uint32_t>(kTagIndxXf) << 24) | ((slot & 0xFFu) << 16) | dstAddr;
  const uint32_t ic = (index << 16) | count;
  std::memcpy(dst, &hdr, 4);
  std::memcpy(dst + 4, &ic, 4);
}
void invalidate_vertices() {
  if (sPendingStateBytes == 0 && !fifo::native_queue_enabled()) { immediate::invalidate_vertices(); return; }
  uint8_t* dst = reserve_pending(4);
  const uint32_t hdr = static_cast<uint32_t>(kTagInvVtx) << 24;
  std::memcpy(dst, &hdr, 4);
}
void array(uint32_t n, const void* data, uint32_t size, bool le) {
  if (sPendingStateBytes == 0 && !fifo::native_queue_enabled()) { immediate::array(n, data, size, le); return; }
  uint8_t* dst = reserve_pending(8u + sizeof(data));
  const uint32_t hdr = (static_cast<uint32_t>(kTagArray) << 24) | (le ? 0x100u : 0u) | (n & 0xFFu);
  std::memcpy(dst, &hdr, 4);
  std::memcpy(dst + 4, &size, 4);
  std::memcpy(dst + 8, &data, sizeof(data));
}
void texture(uint8_t texMapId, const void* newData, uint32_t newWidth, uint32_t newHeight, uint32_t newFormat,
             uint32_t newTlut, bool mips, uint32_t newTexObjId, uint32_t newTexDataVersion) {
  if (sPendingStateBytes == 0 && !fifo::native_queue_enabled()) {
    immediate::texture(texMapId, newData, newWidth, newHeight, newFormat, newTlut, mips, newTexObjId, newTexDataVersion);
    return;
  }
  uint8_t* dst = reserve_pending(28u + sizeof(newData));
  const uint32_t hdr = (static_cast<uint32_t>(kTagTexture) << 24) | (mips ? 0x100u : 0u) | texMapId;
  const uint32_t args[6] = {newWidth, newHeight, newFormat, newTlut, newTexObjId, newTexDataVersion};
  std::memcpy(dst, &hdr, 4);
  std::memcpy(dst + 4, args, sizeof(args));
  std::memcpy(dst + 28, &newData, sizeof(newData));
}
void tlut(uint8_t idx,const void* data,uint32_t format,uint16_t entries,uint32_t id,uint32_t version){flush_pending();fifo::submit_native([=](const uint8_t* _payload0,const uint8_t* _payload1){immediate::tlut(idx,data,format,entries,id,version);});}
void texture_pointer(uint8_t idx,const void* data){flush_pending();fifo::submit_native([=](const uint8_t* _payload0,const uint8_t* _payload1){immediate::texture_pointer(idx,data);});}
void copy_source(int32_t x,int32_t y,int32_t w,int32_t h,bool display){flush_pending();fifo::submit_native([=](const uint8_t* _payload0,const uint8_t* _payload1){immediate::copy_source(x,y,w,h,display);});}
void copy_destination(uint32_t w,uint32_t h,uint32_t fmt,bool half){flush_pending();fifo::submit_native([=](const uint8_t* _payload0,const uint8_t* _payload1){immediate::copy_destination(w,h,fmt,half);});}
void copy_pointer(const void* p){flush_pending();fifo::submit_native([=](const uint8_t* _payload0,const uint8_t* _payload1){immediate::copy_pointer(p);});}
void display_destination(int32_t y,uint32_t h){flush_pending();fifo::submit_native([=](const uint8_t* _payload0,const uint8_t* _payload1){immediate::display_destination(y,h);});}
void screen_space(bool on){flush_pending();fifo::submit_native([=](const uint8_t* _payload0,const uint8_t* _payload1){immediate::screen_space(on);});}
void fill_screen(bool on,float x,float y){flush_pending();fifo::submit_native([=](const uint8_t* _payload0,const uint8_t* _payload1){immediate::fill_screen(on,x,y);});}
void viewport(float x,float y,float w,float h,float nearZ,float farZ){flush_pending();fifo::submit_native([=](const uint8_t* _payload0,const uint8_t* _payload1){immediate::viewport(x,y,w,h,nearZ,farZ);});}
void scissor(int32_t x,int32_t y,int32_t w,int32_t h){flush_pending();fifo::submit_native([=](const uint8_t* _payload0,const uint8_t* _payload1){immediate::scissor(x,y,w,h);});}
void projection(const float* values){flush_pending();fifo::submit_native([=](const uint8_t* _payload0,const uint8_t* _payload1){immediate::projection(reinterpret_cast<const float*>(_payload0));},std::span<const uint8_t>{reinterpret_cast<const uint8_t*>(values),64});}
void polygon_offset(float a,float b,float c,float d,float e){flush_pending();fifo::submit_native([=](const uint8_t* _payload0,const uint8_t* _payload1){immediate::polygon_offset(a,b,c,d,e);});}
void draws_blocking(bool v){flush_pending();fifo::submit_native([=](const uint8_t* _payload0,const uint8_t* _payload1){immediate::draws_blocking(v);});}
void clear(uint8_t flags,int32_t x,int32_t y,int32_t w,int32_t h,uint8_t r,uint8_t g,uint8_t b,uint8_t a,uint32_t z){flush_pending();fifo::submit_native([=](const uint8_t* _payload0,const uint8_t* _payload1){immediate::clear(flags,x,y,w,h,r,g,b,a,z);});}
void offscreen(uint32_t w,uint32_t h,bool begin){flush_pending();fifo::submit_native([=](const uint8_t* _payload0,const uint8_t* _payload1){immediate::offscreen(w,h,begin);});}
void destroy(uint32_t kind,uint64_t v){flush_pending();fifo::submit_native([=](const uint8_t* _payload0,const uint8_t* _payload1){immediate::destroy(kind,v);});}
void debug(uint32_t kind,const char* p,uint32_t size){flush_pending();fifo::submit_native([=](const uint8_t* _payload0,const uint8_t* _payload1){immediate::debug(kind,reinterpret_cast<const char*>(_payload0),size);},std::span<const uint8_t>{reinterpret_cast<const uint8_t*>(p),size});}
void draw_sized(uint8_t op,std::span<const uint8_t> vertices){flush_pending();fifo::submit_native([=](const uint8_t* _payload0,const uint8_t* _payload1){immediate::draw_sized(op,{_payload0,vertices.size()});},vertices);}
void draw_indexed(uint8_t op,uint16_t count,std::span<const uint8_t> indices,std::span<const uint8_t> vertices){flush_pending();fifo::submit_native([=](const uint8_t* _payload0,const uint8_t* _payload1){immediate::draw_indexed(op,count,{_payload0,indices.size()},{_payload1,vertices.size()});},indices,vertices);}
// RL-NX: Stage75 one owned preparation job per mesh; compiled arrays are never copied into the job arena.
#ifdef __SWITCH__
// RL-NX (Stage139): snapshot the original row bytes before the CP ring is
// reused. The queue owns the copy. Each consumed prefix is advanced once.
void grid_strips(std::span<const uint8_t> bytes,uint32_t rows,uint32_t vertices) {
  if (pack141(kTagGrid,rows,vertices,bytes)) return;
  if (bytes.size()>=3u && bytes[2]>=3u) mark_reference(); // RL-NX (Stage168)
  submit_geometry([rows,vertices](const uint8_t* p,const uint8_t*) {
    replay_grid141(p,rows,vertices);
  },bytes,1);
}
// RL-NX (Stage173)
void tiles(std::span<const uint8_t> bytes) {
  // RL-NX (Stage186): the packet writes its groups' texture addresses on the other side, unseen by bp(). Until now a later write
  // of the address sent before the packet counted as a repeat (found once R2_STATE_VERIFY really reached the check).
  rlnx::tiles::Header h;
  std::memcpy(&h, bytes.data(), sizeof h);
  for (uint32_t g = 0; g < h.groups; ++g) {
    rlnx::tiles::Texture t;
    std::memcpy(&t, bytes.data() + sizeof h + g * sizeof t, sizeof t);
    if (t.bp) sSent.bp[t.bp >> 24] = t.bp;
  }
  if (pack141(kTagTiles,0,0,bytes)) return;
  mark_reference();
  submit_geometry([](const uint8_t* p,const uint8_t*) { replay_tiles173(p,false); },bytes,1);
}
#endif
void mesh(rlnx::gxmesh::Mesh* mesh){
 mesh->retain();
 submit_geometry([=](const uint8_t*,const uint8_t*){
  if(fifo::draw_compiled_mesh(*mesh)){
   static bool first=true;if(first){first=false;Module{"gx-mesh"}.info("GX MESHES executed: reusable compiled geometry, one preparation submission per run");} // RL-NX: Stage75 actual execution proof.
   rlnx::gxmesh::counters[3].fetch_add(mesh->draws.size(),std::memory_order_relaxed);
   rlnx::gxmesh::counters[4].fetch_add(1,std::memory_order_relaxed);
#ifdef __SWITCH__
   if(s136::on(s136::Stage138)) translatorNote(1,uint32_t(mesh->draws.size()));
   else
#endif
   for(size_t i=0;i<mesh->draws.size();++i)translatorNote(1);
  }else{
   rlnx::gxmesh::counters[5].fetch_add(1,std::memory_order_relaxed);
   for(const auto& d:mesh->draws)immediate::draw(d.op,uint16_t(d.vertices),{mesh->original.data()+d.offset+3,size_t(d.vertices)*mesh->stride});
  }
  mesh->release();
 },{},2);
}
// RL-NX (Stage87): Ordered coarse native scene pass executed directly on Core 0.
void scene_pass(const aurora::gx::scene::NativePassPayload* payload){
 if(!payload)return;
 flush_pending();
 fifo::submit_native([payload](const uint8_t*,const uint8_t*){
  if(auto* sceneRt=scene::NativeSceneRuntime::ensure_active()){
   (void)sceneRt->execute_scene_pass(*payload,g_gxState);
  }
  delete payload;
 });
}
// RL-NX (Stage89): Core 1 -> Core 0 ordered Hoth whole-pass submission.
void submit_hoth_pass(std::vector<NativeHothBucketSubmit>&& buckets){
 if(buckets.empty())return;
 auto* payload=new aurora::gx::scene::NativePassPayload{};
 payload->family=1;
 payload->draws.reserve(buckets.size());
 for(auto& b:buckets){
  aurora::gx::scene::NativePassDraw d{};
  d.vertices=std::move(b.vertices);
  d.indices.resize(b.indices.size()*sizeof(uint16_t));
  if(!b.indices.empty())std::memcpy(d.indices.data(),b.indices.data(),d.indices.size());
  d.vertexCount=b.vertexCount;d.indexCount=b.indexCount;
  d.primitive=GX_TRIANGLES;d.vtxFmt=GX_VTXFMT0;d.inheritViewFromGx=true;
  auto& ms = d.materialState;
  ms.cullMode = static_cast<GXCullMode>(b.cullMode);
  ms.zCompLocBeforeTex = b.zCompLocBeforeTex;
  ms.depthCompare = b.depthCompare;
  ms.depthUpdate = b.depthUpdate;
  ms.blendMode = static_cast<GXBlendMode>(b.blendMode);
  ms.blendFacSrc = static_cast<GXBlendFactor>(b.blendSrc);
  ms.blendFacDst = static_cast<GXBlendFactor>(b.blendDst);
  ms.blendOp = static_cast<GXLogicOp>(b.blendOp);
  ms.numChans = b.numChans;
  ms.numTevStages = b.numTevStages;
  ms.numTexGens = b.numTexGens;
  for (u32 k = 0; k < 4u; ++k) {
    ms.colorRegs[k] = Vec4<float>{b.kcolors[k][0], b.kcolors[k][1], b.kcolors[k][2], b.kcolors[k][3]};
  }
  for (u32 m = 0; m < b.texMtxCount && m < MaxTexMtx; ++m) {
    ms.texMtxs[m] = Mat3x4<float>{
        Vec4<float>{b.texMtx2x4[m][0], b.texMtx2x4[m][1], b.texMtx2x4[m][2], b.texMtx2x4[m][3]},
        Vec4<float>{b.texMtx2x4[m][4], b.texMtx2x4[m][5], b.texMtx2x4[m][6], b.texMtx2x4[m][7]},
        Vec4<float>{0.f, 0.f, 1.f, 0.f},
    };
  }
  for (u32 g = 0; g < b.numTexGens && g < MaxTexCoord; ++g) {
    ms.tcgs[g].type = static_cast<GXTexGenType>(b.texGens[g].type);
    ms.tcgs[g].src = static_cast<GXTexGenSrc>(b.texGens[g].src);
    ms.tcgs[g].mtx = static_cast<GXTexMtx>(b.texGens[g].mappedMtx);
    ms.tcgs[g].normalize = b.texGens[g].normalize != 0;
    ms.tcgs[g].postMtx = static_cast<GXPTTexMtx>(b.texGens[g].postMtx);
  }
  for (u32 t = 0; t < b.numTevStages && t < MaxTevStages; ++t) {
    const auto& src = b.tevStages[t];
    auto& dst = ms.tevStages[t];
    dst.texCoordId = static_cast<GXTexCoordID>(src.texCoord);
    dst.texMapId = static_cast<GXTexMapID>(src.texMap);
    dst.channelId = static_cast<GXChannelID>(src.channel);
    dst.colorPass.a = static_cast<GXTevColorArg>(src.colorIn[0]);
    dst.colorPass.b = static_cast<GXTevColorArg>(src.colorIn[1]);
    dst.colorPass.c = static_cast<GXTevColorArg>(src.colorIn[2]);
    dst.colorPass.d = static_cast<GXTevColorArg>(src.colorIn[3]);
    dst.alphaPass.a = static_cast<GXTevAlphaArg>(src.alphaIn[0]);
    dst.alphaPass.b = static_cast<GXTevAlphaArg>(src.alphaIn[1]);
    dst.alphaPass.c = static_cast<GXTevAlphaArg>(src.alphaIn[2]);
    dst.alphaPass.d = static_cast<GXTevAlphaArg>(src.alphaIn[3]);
    dst.colorOp.op = static_cast<GXTevOp>(src.colorOp);
    dst.colorOp.bias = static_cast<GXTevBias>(src.colorBias);
    dst.colorOp.scale = static_cast<GXTevScale>(src.colorScale);
    dst.colorOp.clamp = src.colorClamp != 0;
    dst.colorOp.outReg = static_cast<GXTevRegID>(src.colorOutReg);
    dst.alphaOp.op = static_cast<GXTevOp>(src.alphaOp);
    dst.alphaOp.bias = static_cast<GXTevBias>(src.alphaBias);
    dst.alphaOp.scale = static_cast<GXTevScale>(src.alphaScale);
    dst.alphaOp.clamp = src.alphaClamp != 0;
    dst.alphaOp.outReg = static_cast<GXTevRegID>(src.alphaOutReg);
    dst.tevSwapRas = static_cast<GXTevSwapSel>(src.rasSwap);
    dst.tevSwapTex = static_cast<GXTevSwapSel>(src.texSwap);
    dst.kcSel = static_cast<GXTevKColorSel>(src.kColorSel);
    dst.kaSel = static_cast<GXTevKAlphaSel>(src.kAlphaSel);
  }
  payload->draws.push_back(std::move(d));
 }
 scene_pass(payload);
}
void command(const uint8_t* p,uint32_t size){
 AURORA_ASSERT(size,"empty native GX command");const u8 op=p[0];
 if(op>=0x80){AURORA_ASSERT(size>=3,"short native draw");draw(op,read_bits<u16>(p+1),{p+3,size-3});return;}
 switch(op&GX_OPCODE_MASK){
 case 0:break;
 case GX_LOAD_BP_REG&GX_OPCODE_MASK:AURORA_ASSERT(size==5,"native BP size");bp(read_bits<u32>(p+1));break;
 case GX_LOAD_CP_REG:AURORA_ASSERT(size==6,"native CP size");cp(p[1],read_bits<u32>(p+2));break;
 case GX_LOAD_XF_REG:{AURORA_ASSERT(size>=5,"native XF size");auto header=read_bits<u32>(p+1);AURORA_ASSERT(size==5+4*((header>>16)+1),"native XF span");xf(uint16_t(header),{p+5,size-5});break;}
 case GX_LOAD_INDX_A:case GX_LOAD_INDX_B:case GX_LOAD_INDX_C:case GX_LOAD_INDX_D:{
  AURORA_ASSERT(size==5,"native indexed XF size");const u32 header=read_bits<u16>(p+3);
  indexed_xf(12+((op&GX_OPCODE_MASK)-GX_LOAD_INDX_A)/8,read_bits<u16>(p+1),header&0xfff,(header>>12)+1);break;
 }
 case GX_CMD_INVL_VC:invalidate_vertices();break;
 case GX_CMD_CALL_DL:break; // RL-NX: producer already snapshots/inlines original lists.
 default:FATAL("unsupported native GX opcode {:02x}",op);
 }
}
} // namespace aurora::gx::native

#ifdef __SWITCH__
extern "C" void rlnxTotals189(uint64_t* out) { aurora::gx::native::immediate::totals189(out); } // RL-NX (Stage189): [pm-189]
namespace aurora::gx {
// RL-NX (Stage173): the commands that select a group's texture
void fifo::set_tile_texture(const rlnx::tiles::Texture& t) noexcept {
  if (t.bp) native::immediate::bp(t.bp);
  if (t.present)
    native::immediate::texture(t.map, reinterpret_cast<const void*>(uintptr_t(t.data)), t.width, t.height, t.format, t.tlut,
                       t.mips != 0, t.id, t.version);
}
} // namespace aurora::gx
#endif
