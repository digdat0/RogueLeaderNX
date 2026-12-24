"""RL-NX Stage 181. The natives for Revenge on Yavin (hle_yavin181.cpp), cut out of the source: the collision tree's box test
against the game's own axis-by-axis order (7FCA8BD0 / 7FCA8114), the trail's vector helpers against the translated arithmetic,
the matrix packet, and the hooks. The real proof is R2_YAVIN_VERIFY=1 in the PC program (pipe bytes and memory, both ways)."""
from pathlib import Path
import re
import subprocess
import tempfile

root = Path(__file__).resolve().parents[2]
src = (root / "src/runtime/hle_yavin181.cpp").read_text(encoding="utf-8")


def cut(start, end):
    a = src.index(start)
    return src[a:src.index(end, a)]


# RL-NX (Stage183): the vertices and corners moved to vector code; test_stage183.py checks them
vec = cut("struct V3 {", "inline float clampF(")
miss = cut("    bool misses(const float* lo", "    void leaf(u32 node").replace("#ifdef __SWITCH__", "#if 0")
mtx = cut("constexpr u32 kMtxBytes", "// ---- repeated models")
code = r"""
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <random>
using u8 = uint8_t; using u32 = uint32_t; using s32 = int32_t;
static float bflt(u32 v) { float f; memcpy(&f, &v, 4); return f; }
static u32 fbits(float f) { u32 v; memcpy(&v, &f, 4); return v; }
static u32 ld32be(const u8* p) { return u32(p[0]) << 24 | u32(p[1]) << 16 | u32(p[2]) << 8 | p[3]; }
static void st32be(u8* p, u32 v) { p[0] = u8(v >> 24); p[1] = u8(v >> 16); p[2] = u8(v >> 8); p[3] = u8(v); }
static float fmaF(float a, float b, float c) { return std::fmaf(a, b, c); }
static double fma_(double a, double b, double c) { return std::fma(a, b, c); }
static double rsingle(double v) { return double(float(v)); }
static float frsqrteF(float v) { return float(1.0 / std::sqrt(double(v))); }
""" + vec + mtx + r"""
struct Sweep { float radius, halfF, o[3], s[3]; bool flat;
""" + miss + r"""
};
// 7FCA8BD0: axis by axis, leaving at the first violation; the radius as 7FCA8114 adds it
static bool original(const float* o, const float* d, const float* lo, const float* hi, float radius) {
    float in = 0.0f, stop = 1.0f;
    for (int i = 0; i < 3; ++i) {
        const float size = hi[i] - lo[i], rel = o[i] - fmaF(size, 0.5f, lo[i]), e = radius + 0.5f * size;
        if (d[i] == 0.0f) { if (!(rel <= e && rel >= -e)) return true; continue; }
        const float a = (e - rel) / d[i], b = (-e - rel) / d[i];
        if (d[i] < 0.0f) { if (a > stop) return true; if (a > in) in = a; if (b < in) return true; if (b < stop) stop = b; }
        else { if (a < in) return true; if (a < stop) stop = a; if (b > stop) return true; if (b > in) in = b; }
    }
    return false;
}
int main() {
    std::mt19937 rng(181);
    const auto f = [&](float r) { return (float(rng() % 200001) - 100000.0f) * r * 1e-5f; };
    u32 hits = 0, flats = 0;
    for (int n = 0; n < 2000000; ++n) {
        Sweep w{rng() % 3 ? 0.0f : std::fabs(f(20)), 0.5f, {}, {}, false};
        float lo[3], hi[3];
        for (int i = 0; i < 3; ++i) {
            w.o[i] = f(100); w.s[i] = rng() % 12 ? f(150) : 0.0f; w.flat |= w.s[i] == 0.0f;
            const float c = rng() % 5 ? f(100) : w.o[i], r = std::fabs(f(60)); lo[i] = c - r; hi[i] = c + r;
            if (rng() % 9 == 0) hi[i] = w.o[i]; // touching: equal values
        }
        const bool want = original(w.o, w.s, lo, hi, w.radius);
        if (w.misses(lo, hi) != want) { printf("FAIL box %d\n", n); return 1; }
        hits += !want; flats += w.flat;
    }
    if (hits < 20000 || flats < 20000) { puts("FAIL the cases are too thin"); return 1; }
    for (int n = 0; n < 300000; ++n) {
        const V3 a{f(500), f(500), f(500)}, b{f(3), f(3), f(3)};
        const V3 c = cross(a, b), u = unit(a);
        const double k = 1.0 / std::sqrt(rsingle(std::fma(double(a.z), double(a.z), rsingle(double(a.x) * a.x)) + rsingle(double(a.y) * a.y)));
        if (c.x != std::fmaf(a.y, b.z, -(a.z * b.y)) || c.y != std::fmaf(a.z, b.x, -(a.x * b.z)) || c.z != a.x * b.y - b.x * a.y ||
            u.x != float(a.x * k) || u.z != float(a.z * k)) { printf("FAIL vector %d\n", n); return 1; }
    }
    u8 m[48]; float in[12];
    for (int i = 0; i < 12; ++i) { in[i] = f(40); st32be(m + 4 * i, fbits(in[i])); }
    Matrix r; matrixPlan(m, r, 0.0f);
    const u8 h0[5] = {0x10, 0, 11, 0, 0}, h1[5] = {0x10, 0, 11, 0, 0x78}, h2[5] = {0x10, 0, 8, 4, 0};
    const float k = frsqrteF(std::fmaf(in[8], in[8], std::fmaf(in[4], in[4], in[0] * in[0])));
    if (memcmp(r.bytes, h0, 5) || memcmp(r.bytes + 5, m, 48) || memcmp(r.bytes + 53, h1, 5) || memcmp(r.bytes + 58, m, 12) || ld32be(r.bytes + 70) ||
        memcmp(r.bytes + 106, h2, 5) || ld32be(r.bytes + 111) != fbits(in[0] * k) || ld32be(r.bytes + 143) != fbits(in[10] * k) || r.normal[3] != fbits(in[4] * k)) { puts("FAIL matrix"); return 1; }
    puts("ok"); return 0;
}
"""
with tempfile.TemporaryDirectory() as d:
    f, exe = Path(d) / "t.cpp", Path(d) / "t.exe"
    f.write_text(code)
    subprocess.run(["g++", "-std=c++20", "-O2", "-ffp-contract=off", "-Wall", "-Wextra", "-Werror", "-Wno-unused-function", str(f), "-o", str(exe)], check=True)
    r = subprocess.run([str(exe)], capture_output=True, text=True)
    assert r.returncode == 0 and r.stdout.strip() == "ok", r.stdout

hooks = (root / "config/GSWE64/hooks.txt").read_text(encoding="utf-8")
syms = (root / "config/GSWE64/symbols.txt").read_text(encoding="utf-8")
for addr, name in (("7FC7B278", "ShipTrail181"), ("7FCA522C", "CollisionTree181"), ("7FD2731C", "ModelMatrixSend181"), ("8003218C", "VertexDescriptorSend181")):
    assert re.search(rf"^{addr} {name}\b", syms, re.M) and f"\nhle {name}\n" in hooks and f"\nabi {name}\n" in hooks, name
    body = cut(f"void hle_{name}(Ctx& c)", "\n}\n")
    assert f"f_{addr}_orig(c)" in body, name                        # there is always a way back to the game's own code
trail = cut("void hle_ShipTrail181", "\n}\n")
assert "if (s32(c.r[4]) != 2) return;" in trail                       # pass 2 draws (it was the wrong way round once: no trails at all)
assert trail.rindex("trailStore(t)") < trail.rindex("trailDraw(c, t)")  # the spans are used before any guest call
cm = (root / "switch/CMakeLists.txt").read_text(encoding="utf-8")
assert re.search(r"hle_yavin181\.cpp\" PROPERTIES COMPILE_OPTIONS \"-ffp-contract=off\"", cm)
print("PASS: Stage 181 Yavin natives")
