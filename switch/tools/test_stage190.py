"""RL-NX Stage 190: a register write is turned away in the parser only when it repeats, in full, what the bridge and the graphics
thread already hold, for a register without an action of its own; and an equal format write keeps the computed vertex sizes."""
from pathlib import Path
import subprocess
import tempfile

root = Path(__file__).resolve().parents[2]
br = (root / "src/runtime/gfx/gx_bridge.cpp").read_text(encoding="utf-8")
ff = (root / "src/runtime/hw/gx_fifo.cpp").read_text(encoding="utf-8")
hd = (root / "extern/aurora/lib/gx/native_translator.hpp").read_text(encoding="utf-8")
def cut(s, a, b):
    i = s.index(a)
    return s[i:s.index(b, i)]
simple = cut(br, "constexpr std::array<u8, 256> makeSimpleBpTable()", "// RL-NX (Stage117): Hoisted")
table = cut(br, "constexpr std::array<u8, 256> makeRepeatBpTable()", "#if defined(RL_NX_PCTEST) && !defined(RL_NX_PCPROFILE)\n// R2_REPEAT_VERIFY")
funcs = cut(br, 'extern "C" bool rlnxRepeatBp(const u8* p) {', "// RL-NX: The complete original path remains")
sent = cut(hd, "constexpr uint32_t kXfRegs190", "uint32_t pending_bytes()").replace("extern SentState sSent;", "SentState sSent;") \
    .replace("extern uint64_t sDropped175[4];", "uint64_t sDropped175[4]{};").replace("extern const bool sRepeatLive;", "bool sRepeatLive = true;")
vtx = cut(ff, "void cpVtxWrite(VtxState& s, u8 reg, u32 v) {", "\n}\n") + "\n}\n"
# every fast sink call for a register write must ask first, in the ring loop and in the display list loop
for what in ("Bp", "Cp", "Xf"):
    assert ff.count(f"!rlnxRepeat{what}(src + pos)") == 1 and ff.count(f"!rlnxRepeat{what}(base + pos)") == 1, what
code = r"""
#include <array>
#include <bitset>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <random>
using u8 = uint8_t; using u16 = uint16_t; using u32 = uint32_t; using u64 = uint64_t;
constexpr u32 kScreenSpaceMarker = 0x46, kXfShadow = 0x1058;
#define RLNX_REPEAT(p, len) do {} while (0)
#define RLNX_REPEAT_ALL(p, len) do {} while (0)
namespace native { namespace detail {
""" + sent + r"""
} int commands = 0; void source_command() { ++commands; } }
namespace fifo { namespace detail { bool sNativeQueueFast = true; } }
struct { bool natActive = true, hasOvr = false, noEmbossFast = false; } s_onCmdFlags;
bool frameOk = true; bool onCommandFastOk() { return frameOk; }
u32 be32(const u8* p) { return u32(p[0]) << 24 | u32(p[1]) << 16 | u32(p[2]) << 8 | p[3]; }
u32 s_bp[256], s_cp[256], s_bpMask = 0xFFFFFF, s_xfMem[kXfShadow]; u16 s_xfBlock[kXfShadow];
std::bitset<256> s_bpValid, s_cpValid;
struct { u32 base, stride; } s_arrays[16];
""" + simple + table + funcs + r"""
struct VtxState { u32 vcdLo = 0, vcdHi = 0, vatA[8]{}, vatB[8]{}, vatC[8]{}; u8 vsOk = 0; };
""" + vtx + r"""
#define CHECK(x) do { if (!(x)) { printf("line %d: %s (register %02X)\n", __LINE__, #x, r); return 1; } } while (0)
int main() {
  auto& sent = native::detail::sSent;
  constexpr auto known = native::detail::kKnown175;
  std::mt19937 rng(190);
  // each condition on its own must be able to refuse
  auto gates = [&](auto ask) {
    if (!ask()) return false;
    bool ok = true;
    frameOk = false; ok &= !ask(); frameOk = true;
    s_onCmdFlags.natActive = false; ok &= !ask(); s_onCmdFlags.natActive = true;
    s_onCmdFlags.hasOvr = true; ok &= !ask(); s_onCmdFlags.hasOvr = false;
    native::detail::sRepeatLive = false; ok &= !ask(); native::detail::sRepeatLive = true;
    fifo::detail::sNativeQueueFast = false; ok &= !ask(); fifo::detail::sNativeQueueFast = true;
    return ok && ask();
  };
  u32 bpYes = 0, cpYes = 0, xfYes = 0;
  for (u32 r = 0; r < 256; ++r) {
    const u32 v = rng() & 0xFFFFFF, raw = r << 24 | v;
    const u8 c[5] = {0x61, u8(r), u8(v >> 16), u8(v >> 8), u8(v)};
    auto ask = [&] { return rlnxRepeatBp(c); };
    sent.forget(); s_bpMask = 0xFFFFFF;
    CHECK(!ask());
    if (r == 0xFE) continue;
    sent.maskFull = true; sent.bp[r] = raw; s_bp[r] = v; s_bpValid.set(r);
    // registers with an action on either side: copies, tokens, texture loads and invalidation, scissor, box offset, the brackets
    const bool acts = r == 0 || r == 0x20 || r == 0x21 || r == 0x45 || r == 0x47 || r == 0x48 || r == 0x52 || r == 0x59 || r == 0x65 ||
                      r == 0x66 || r == kScreenSpaceMarker;
    if (acts) { CHECK(!ask()); continue; }
    CHECK(gates(ask)); ++bpYes;
    for (int bit = 0; bit < 24; ++bit) {
      s_bp[r] ^= 1u << bit; CHECK(!ask()); s_bp[r] ^= 1u << bit;
      sent.bp[r] ^= 1u << bit; CHECK(!ask()); sent.bp[r] ^= 1u << bit;
    }
    s_bpMask = 0xFF; CHECK(!ask()); s_bpMask = 0xFFFFFF;
    sent.maskFull = false; CHECK(!ask()); sent.maskFull = true;
    CHECK(ask());
  }
  { // the mask itself: only a full one over a full one
    const u32 r = 0xFE; const u8 full[5] = {0x61, 0xFE, 0xFF, 0xFF, 0xFF}, part[5] = {0x61, 0xFE, 0, 0xFF, 0xFF};
    sent.maskFull = true; s_bpMask = 0xFFFFFF; CHECK(rlnxRepeatBp(full)); CHECK(!rlnxRepeatBp(part));
    sent.maskFull = false; CHECK(!rlnxRepeatBp(full)); sent.maskFull = true;
    s_bpMask = 0xFFFF; CHECK(!rlnxRepeatBp(full)); CHECK(!rlnxRepeatBp(part)); s_bpMask = 0xFFFFFF;
  }
  for (u32 r = 0; r < 256; ++r) {
    const u32 v = rng();
    const u8 c[6] = {8, u8(r), u8(v >> 24), u8(v >> 16), u8(v >> 8), u8(v)};
    auto ask = [&] { return rlnxRepeatCp(c); };
    sent.forget(); CHECK(!ask());
    s_cp[r] = v; CHECK(!ask()); s_cpValid.set(r);
    const bool array = r >= 0xA0 && r <= 0xAF;
    if (array) { s_arrays[r - 0xA0].base = ~v; CHECK(!ask()); s_arrays[r - 0xA0].base = v & 0x03FFFFFF; }
    else { CHECK(!ask()); sent.cp[r] = known | v; }
    if (r == 0x30) { CHECK(!ask()); continue; }
    CHECK(gates(ask)); ++cpYes;
    for (int bit = 0; bit < 32; ++bit) {
      s_cp[r] ^= 1u << bit; CHECK(!ask()); s_cp[r] ^= 1u << bit;
      if (!array) { sent.cp[r] ^= 1u << bit; CHECK(!ask()); sent.cp[r] ^= 1u << bit; }
    }
  }
  for (u32 r = 0; r < 0x10000; ++r) {
    const u32 v = rng();
    const u8 c[9] = {0x10, 0, 0, u8(r >> 8), u8(r), u8(v >> 24), u8(v >> 16), u8(v >> 8), u8(v)};
    auto ask = [&] { return rlnxRepeatXf(c); };
    sent.forget(); CHECK(!ask());
    if (r < 0x1000 || r >= 0x1058) continue;
    const u32 x = r - 0x1000;
    s_xfMem[r] = v; CHECK(!ask()); sent.xf[x] = known | v; CHECK(!ask()); s_xfBlock[r] = 1;
    if (x == 0x09 || x == 0x18 || x == 0x3F || (x >= 0x1A && x <= 0x26)) { CHECK(!ask()); continue; }
    CHECK(gates(ask)); ++xfYes;
    s_onCmdFlags.noEmbossFast = true; CHECK(!ask()); s_onCmdFlags.noEmbossFast = false;
    for (int bit = 0; bit < 32; ++bit) {
      s_xfMem[r] ^= 1u << bit; CHECK(!ask()); s_xfMem[r] ^= 1u << bit;
      sent.xf[x] ^= 1u << bit; CHECK(!ask()); sent.xf[x] ^= 1u << bit;
    }
  }
  // the format tracker: a size marked current is one computed from the present registers
  VtxState s, at[8]; 
  auto same = [](const VtxState& a, const VtxState& b, u32 f) {
    return a.vcdLo == b.vcdLo && a.vcdHi == b.vcdHi && a.vatA[f] == b.vatA[f] && a.vatB[f] == b.vatB[f] && a.vatC[f] == b.vatC[f]; };
  u32 stood = 0;
  for (u32 i = 0, r = 0; i < 2000000; ++i) {
    const u32 f = rng() & 7; const u32 regs[5] = {0x50, 0x60, 0x70 + f, 0x80 + f, 0x90 + f};
    r = regs[rng() % 5]; const u32 v = rng() & 1;
    cpVtxWrite(s, u8(r), v);
    CHECK((r == 0x50 ? s.vcdLo : r == 0x60 ? s.vcdHi : r < 0x78 ? s.vatA[f] : r < 0x88 ? s.vatB[f] : s.vatC[f]) == v);
    for (u32 g = 0; g < 8; ++g) if (s.vsOk >> g & 1) { CHECK(same(s, at[g], g)); ++stood; }
    const u32 g = rng() & 7; at[g] = s; s.vsOk |= u8(1u << g);
  }
  const u32 r = 0; CHECK(stood > 100000 && bpYes > 200 && cpYes > 200 && xfYes > 60);
  printf("ok: %u BP, %u CP, %u XF registers can be turned away\n", bpYes, cpYes, xfYes);
}
"""
with tempfile.TemporaryDirectory(dir=root / "build-switch/tmp") as d:
    src = Path(d) / "repeat.cpp"
    src.write_text(code, encoding="utf-8")
    exe = Path(d) / "repeat.exe"
    subprocess.run(["g++", "-std=c++20", "-O1", "-Wall", str(src), "-o", str(exe)], check=True)
    subprocess.run([str(exe)], check=True)
