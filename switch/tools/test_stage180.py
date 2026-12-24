"""RL-NX Stage 180. Swaying ground (Yavin, Kothlis, Academy) in the terrain row builder: the wave table's samples against the
game's own bit arithmetic (7FCC3BC4 / 7FCC3D88), and both vertex sets accepted. The real proof is R2_TERRAIN_VERIFY=1 in the PC
program, which compares whole builds with the game's bytes; this test keeps the pieces from drifting."""
from pathlib import Path
import re
import subprocess
import tempfile

root = Path(__file__).resolve().parents[2]
src = (root / "src/runtime/hle_terrain_build.cpp").read_text(encoding="utf-8")


def cut(start, end):
    a = src.index(start)
    return src[a:src.index(end, a)]


wave = cut("struct Wave {", "struct Env {")
sway = cut("struct Sway {", "// 7FCC3BC4\nu8* swayLast")
sway = sway[:sway.index("inline u8* emit(")]
code = r"""
#include <cstdint>
#include <cstdio>
#include <cmath>
#include <random>
#include <vector>
using u8 = uint8_t; using s8 = int8_t; using u16 = uint16_t; using s16 = int16_t; using u32 = uint32_t; using s32 = int32_t;
static float fmaF(float a, float c, float b) { return std::fma(a, c, b); }
""" + wave + sway + r"""
static u32 rotl(u32 v, int n) { return (v << n) | (v >> (32 - n)); }
// the original: the place goes into the two table pointers' low bits
static u32 place(const Wave& v, u32 x, u32 z) {
    u32 a = 0x80010000u, b = 0x80020000u;
    a = (rotl(x, 29) & 0x1Eu) | (a & 0xFFFFFFE1u); a = (rotl(z, 1) & 0x1E0u) | (a & 0xFFFFFE1Fu);
    b = (rotl(x, 25) & 0x1Eu) | (b & 0xFFFFFFE1u); b = (rotl(z, 29) & 0x1E0u) | (b & 0xFFFFFE1Fu);
    return u32(v.fine[(a & 0x1FFu) >> 1] ^ v.coarse[(b & 0x1FFu) >> 1]);
}
int main() {
    std::mt19937 rng(180);
    std::vector<u8> table(0x4000);
    for (auto& b : table) b = u8(rng());
    Wave v{};
    for (int i = 0; i < 256; ++i) v.fine[i] = u16(rng() & 0x3FEu), v.coarse[i] = u16(rng() & 0x3FEu);
    v.height = table.data() + 0x100; v.depth = 3.25f;
    for (int n = 0; n < 200000; ++n) {
        const u32 d = 16u << (rng() % 5), x = rng() & 0xFFFF0u, z = (rng() & 0xFFFF0u) - 0x4000u;
        const u8 cell[7] = {u8(rng())}, shade = u8(rng());
        const Sway s = WaveRows(v, z, d).at(x, cell, &shade);
        const u8* h = v.height + place(v, x, z);
        const auto g = [&](u32 a, u32 b) { return float(s8(v.height[0x400u + place(v, a, b)])); };
        const float height = float(s16((h[0] << 8) | h[1])) / 128.0f;
        if (s.h != height || s.depth != (height - float(s8(cell[0]))) * v.depth || s.ny != -float(d) || s.shade != float(shade) ||
            s.gx != g(x - d, z) - g(x + d, z) || s.gz != g(x, z - d) - g(x, z + d)) { printf("FAIL sample %d\n", n); return 1; }
        const Sway t = WaveRows(v, z + d, d).at(x, cell, &shade), m = halfway(s, t);
        if (m.h != (s.h + t.h) * 0.5f || m.gz != (s.gz + t.gz) * 0.5f || m.ny != s.ny) { puts("FAIL halfway"); return 1; }
        if (mix(s, t, 0).h != s.h) { puts("FAIL mix"); return 1; }
    }
    puts("ok"); return 0;
}
"""
with tempfile.TemporaryDirectory() as d:
    f, exe = Path(d) / "t.cpp", Path(d) / "t.exe"
    f.write_text(code)
    subprocess.run(["g++", "-std=c++20", "-O2", "-Wall", "-Wextra", "-Werror", str(f), "-o", str(exe)], check=True)
    r = subprocess.run([str(exe)], capture_output=True, text=True)
    assert r.returncode == 0 and r.stdout.strip() == "ok", r.stdout

row = cut("void hle_HeightTerrainRow173", "// RL-NX (Stage175): HeightTerrainBuild drops")
for fn, along, between in (("7FCC26A8", "7FCC3BC4", "along"), ("7FCC28F0", "7FCC3D88", "0x7FCC4748u"),
                           ("7FCC233C", "7FCC33C4", "along"), ("7FCC23F0", "7FCC3494", "0x7FCC37DCu")):
    assert re.search(rf"fn == 0x{fn}u && along == 0x{along}u && between == {between}", row), fn
assert "!s_waveOpen && !openWave()" in row                          # a table that cannot be read: back to the game
assert src.count("s_refused = s_waveOpen = false") == 2             # the phase is read again for every build
assert "holds(s_env.wave.guest, s_env.wave.bytes)" in src           # freed while rows wait: they are finished first
build = cut("void buildRow(", "// --- the queue")
assert build.index("if (r.sways)") < build.index("stripLast(")
print("PASS: Stage 180 swaying ground")
