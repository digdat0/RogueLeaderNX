// RL-NX: Stage71 direct GX translator. Original spans in, prepared native render packets out.
#pragma once
#include <atomic> // RL-NX (Stage106): Inline source_command() counter.
#include <cstdint>
#include <span>
#include <vector>
#include "prepared_state.hpp"
extern "C" void rlnxGxTranslatorSet(int);
extern "C" int rlnxGxTranslatorOn();
extern "C" int rlnxGxTranslatorActive();
extern "C" void rlnxGxTranslatorBoot();
// RL-NX: Stage73 independently saved, boot-latched preparation scheduler.
extern "C" void rlnxGxScheduledSet(int);
extern "C" int rlnxGxScheduledOn();
extern "C" int rlnxGxScheduledActive();
extern "C" void rlnxGxScheduleTotals(uint64_t*); // RL-NX: Stage73 jobs, bytes, boundaries, backpressure.
extern "C" void rlnxGxTranslatorTotals(uint64_t*);
// RL-NX (Stage87): Boot-latched native scene replacement control and telemetry.
extern "C" void rlnxNativeSceneSet(int);
extern "C" int rlnxNativeSceneOn();
extern "C" int rlnxNativeSceneActive();
extern "C" void rlnxNativeSceneBoot();
extern "C" void rlnxNativeSceneTotals(uint64_t*);
namespace rlnx::gxmesh {struct Mesh;} // RL-NX: Stage75 compiled mesh lease.
namespace aurora::gx::scene {struct NativePassPayload;} // RL-NX (Stage87): Coarse native pass.
namespace aurora::gx::native {
inline bool active(){return rlnxGxTranslatorActive()!=0;}
// RL-NX: Same single-producer ownership handoff as the input ring: no new submissions during a caller borrow.
void install_sync(void(*)());
void synchronize();
void flush_pending(); // RL-NX: Stage73 close a compact BP state run before publishing/fencing.
// RL-NX (Stage106): Inline source_command() eliminates ~50k cross-TU calls/frame on Core 2.
namespace detail {
extern uint64_t sSourceCommands;
extern std::atomic<uint64_t> sSourceCommandsPub;
}
// RL-NX (Stage175, moved here in Stage190): the register values the graphics thread will hold once it has applied everything sent
// so far. Written by the bridge only (command_processor.cpp bp/cp/xf/tiles).
namespace detail {
constexpr uint32_t kXfRegs190 = 0x58;
struct SentState {
  uint32_t bp[256];
  uint64_t cp[256], xf[kXfRegs190]; // bit 32: known
  bool maskFull;                    // BP FE has no partial mask waiting for the next write
  SentState() { forget(); }
  void forget() {
    for (uint32_t r = 0; r < 256; ++r) bp[r] = ~(r << 24); // never a value of this register
    for (auto& v : cp) v = 0;
    for (auto& v : xf) v = 0;
    maskFull = false;
  }
};
extern SentState sSent;
extern uint64_t sDropped175[4]; // BP, CP, XF, failed checks
extern const bool sRepeatLive;  // repeats may be turned away early (R2_STATE_DROP not 0, no R2_STATE_VERIFY)
constexpr uint64_t kKnown175 = uint64_t(1) << 32;
constexpr bool holds_bp(uint32_t r) { return r != 0 && r != 0x45 && r != 0x52 && r != 0x65 && r != 0x66 && r != 0xFE; }
constexpr bool holds_cp(uint32_t r) { return r != 0x30 && (r & 0xF0u) != 0xA0u; }
constexpr bool holds_xf(uint32_t r) { return r < kXfRegs190 && r != 0x09 && r != 0x18 && r != 0x3F && (r < 0x1A || r > 0x26); }
uint32_t pending_bytes() noexcept; // R2_REPEAT_VERIFY (PC program)
}
inline void source_command() noexcept {
  const uint64_t n = ++detail::sSourceCommands;
  if ((n & 255u) == 0) [[unlikely]] detail::sSourceCommandsPub.store(n, std::memory_order_relaxed);
}
void dropped175(uint64_t* out); // RL-NX (Stage175): register writes the bridge did not forward (BP, CP, XF, failed checks)
void source_commands(uint32_t); // RL-NX: Stage75 account original commands replaced by a mesh.
void mesh(rlnx::gxmesh::Mesh*);
#ifdef __SWITCH__
// RL-NX (Stage139): one ordered snapshot job, never a borrowed FIFO pointer.
void grid_strips(std::span<const uint8_t>,uint32_t rows,uint32_t vertices);
// RL-NX (Stage173): tiles of one texture (tile_packet.hpp Header with groups 0, then tile records); arrays and texture are set.
void tiles(std::span<const uint8_t>);
#endif
void scene_pass(const aurora::gx::scene::NativePassPayload* payload); // RL-NX (Stage87): takes ownership.
// RL-NX (Stage89): Plain-POD Core 1 -> Core 0 Hoth pass bucket (no Dawn/Abseil headers in runtime).
struct NativeHothTevStage {
  uint8_t texCoord = 0xFF, texMap = 0xFF, channel = 0xFF;
  uint8_t colorIn[4]{15, 15, 15, 15};
  uint8_t alphaIn[4]{7, 7, 7, 7};
  uint8_t colorOp = 0, colorBias = 0, colorScale = 0, colorClamp = 1, colorOutReg = 0;
  uint8_t alphaOp = 0, alphaBias = 0, alphaScale = 0, alphaClamp = 1, alphaOutReg = 0;
  uint8_t rasSwap = 0, texSwap = 0, kColorSel = 0, kAlphaSel = 0;
};
struct NativeHothTexGen {
  uint8_t type = 1, src = 0, normalize = 0, postMtx = 0x7D;
  uint32_t mappedMtx = 60;
};
struct NativeHothBucketSubmit {
  std::vector<uint8_t> vertices;
  std::vector<uint16_t> indices;
  uint32_t vertexCount = 0;
  uint32_t indexCount = 0;
  uint8_t cullMode = 1;
  bool zCompLocBeforeTex = true;
  bool depthCompare = true;
  bool depthUpdate = true;
  uint8_t blendMode = 0, blendSrc = 4, blendDst = 5, blendOp = 0;
  uint8_t numChans = 0, numTevStages = 0, numTexGens = 0, texMtxCount = 0;
  float kcolors[4][4]{};
  float texMtx2x4[10][8]{};
  NativeHothTexGen texGens[8]{};
  NativeHothTevStage tevStages[16]{};
};
void submit_hoth_pass(std::vector<NativeHothBucketSubmit>&& buckets);
void violation(bool decode);
void command(const uint8_t*,uint32_t);
void bp(uint32_t);
void cp(uint8_t,uint32_t);
void xf(uint16_t,std::span<const uint8_t>);
void draw(uint8_t,uint16_t,std::span<const uint8_t>);
void indexed_xf(uint32_t,uint32_t,uint16_t,uint16_t);
void invalidate_vertices();
void array(uint32_t,const void*,uint32_t,bool);
void texture(uint8_t,const void*,uint32_t,uint32_t,uint32_t,uint32_t,bool,uint32_t,uint32_t);
void tlut(uint8_t,const void*,uint32_t,uint16_t,uint32_t,uint32_t);
void texture_pointer(uint8_t,const void*);
void copy_source(int32_t,int32_t,int32_t,int32_t,bool display);
void copy_destination(uint32_t,uint32_t,uint32_t,bool);
void copy_pointer(const void*);
void display_destination(int32_t,uint32_t);
void screen_space(bool);
void fill_screen(bool,float,float);
void viewport(float,float,float,float,float,float);
void scissor(int32_t,int32_t,int32_t,int32_t);
void projection(const float*);
void polygon_offset(float,float,float,float,float);
void draws_blocking(bool);
void clear(uint8_t,int32_t,int32_t,int32_t,int32_t,uint8_t,uint8_t,uint8_t,uint8_t,uint32_t);
void offscreen(uint32_t,uint32_t,bool begin);
void destroy(uint32_t kind,uint64_t value);
void debug(uint32_t kind,const char*,uint32_t);
void draw_sized(uint8_t,std::span<const uint8_t>);
void draw_indexed(uint8_t,uint16_t,std::span<const uint8_t>,std::span<const uint8_t>);
} // namespace aurora::gx::native
