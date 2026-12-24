"""RL-NX Stage 184. The quick path for repeated scattered objects (struct Repeat, cut out of hle_yavin181.cpp) beside a stand-in
for the game's model pass that depends on everything the real one does: the last model, the colour cache, the lights, the
material's sort, data that changes between frames or in an interrupt. Some of its models are made so that no template fits
(a second matrix, two passes that draw). Pipe bytes and guest memory must be those of a run without the quick path.
The real pass is compared in the PC test program: R2_YAVIN_VERIFY=1."""
from pathlib import Path
import os
import subprocess
import tempfile
from concurrent.futures import ThreadPoolExecutor

root = Path(__file__).resolve().parents[2]
src = (root / "src/runtime/hle_yavin181.cpp").read_text(encoding="utf-8")
base = (root / "switch/tools/test_stage183.py").read_text(encoding="utf-8")
CLANG = "C:/Program Files/LLVM/bin/clang++.exe"


def cut(text, start, end):
    a = text.index(start)
    return text[a:text.index(end, a)]


common = cut(base, 'common = r"""', '"""\n\nscatter').replace('common = r"""', "")
matrix = cut(src, "constexpr u32 kMtxBytes", "// ---- repeated models")
repeat = cut(src, "struct Repeat {", "} s_repeat;") + "};\n"

code = common + r"""
#include <cassert>
#define rd32F(M, a) rd32(a)
#define rd32S(M, a) rd32(a)
#define rd8F(M, a) rd8(a)
#define rd16F(M, a) rd16(a)
#define wr32F(M, a, v) wr32(a, v)
#define wr8F(M, a, v) (*at(a) = u8(v))
static u8* memBase() { return mem; }
static float frsqrteF(float v) { return 1.0f / std::sqrt(v); }
static void logf(const char*, const char*, ...) {}
static bool g_irqPending = false, g_oracleIo = false, quickOn = false;
static u64 g_safepoints = 0;
static bool on(u32) { return quickOn; }
static bool gxNativeFifoReady() { return true; }
static std::vector<u8> pipe_;
static void gxNativeFifoAppend(const u8* b, u32 n) { pipe_.insert(pipe_.end(), b, b + n); }
static u32 gxTapPos(u32& pending) { pending = 0; return u32(pipe_.size()); }
static u32 gxTapRead(u32 pos, u32, u8* out, u32 max) { const u32 n = u32(pipe_.size()) - pos; if (n > max) return 0; memcpy(out, pipe_.data() + pos, n); return n; }
""" + matrix + repeat + r"""
using R = Repeat;
constexpr u32 kMat = 0x80090000u, kModels = 0x80100000u, kNoise = 0x80200000u, kState = 0x80201000u, kEvents = 0x80202000u;
enum { kPlain, kMoving, kTwice, kLong, kKinds };       // kMoving: a second matrix in the stream; kTwice: both passes draw
static u32 rare[4];
static void b(std::initializer_list<u32> v) { for (u32 x : v) pipe_.push_back(u8(x)); }
static void w(u32 v) { u8 t[4]; st32be(t, v); pipe_.insert(pipe_.end(), t, t + 4); }
// the lights, one by one like 7FD2F26C
static u32 lights(const float* p, float radius) {
    const u32 count = rd32(R::kLightState + 52), limit = rd32(R::kLightState + 24), filter = rd32(R::kLightState);
    u32 slot = 0, all = 0, ids = 0;
    for (u32 i = 0; i < count; ++i) {
        const u32 r = R::kLights + 80 * rd8(R::kLights + 20508 + i) + 28;
        if (!(rd32(r + 8) & filter)) continue;
        const u32 type = rd32(r); if (type < 1 || type > 3) continue;
        if (type != 1) {
            const float dx = p[0] - konst(r + 28), dy = p[1] - konst(r + 32), dz = p[2] - konst(r + 36), far = radius + konst(R::kLightScale) * konst(r + 64);
            if (std::fmaf(dz, dz, dx * dx) + dy * dy >= far * far) continue;
        }
        ids = ids * 31 + i + 1; all |= 1u << slot;
        if (++slot >= limit) break;
    }
    return ids * 256 + all;
}
static u64 script;                                      // what happens in the passes, the same for both runs
static void event() {                                   // an interrupt: guest code runs and may change what the pass reads
    if (!g_irqPending) return;
    g_irqPending = false; ++g_safepoints; wr32(kNoise, rd32(kNoise) * 5 + 1); ++rare[0];
}
static void pass(u32 mdl, u32 matrix, u32 which) {
    const u32 mesh = rd32(rd32(mdl + 8)), list = rd32(mesh + (which ? 8 : 4)), kind = rd32(mesh + 0x20);
    if (!list) return;
    b({8, 0x30, 1, 2, 3, 4, 0x10, 0, 0, 0x10, 0x18, 1, 2, 3, 4});
    Matrix r; matrixPlan(at(matrix), r, konst(0x800A0000u - 0x5540u));
    pipe_.insert(pipe_.end(), r.bytes, r.bytes + kMtxBytes);
    for (u32 i = 0; i < 9; ++i) wr32(R::kNormal + 4 * i, r.normal[i]);
    const u32 sph = rd32(mesh + 0x10); float p[3];
    for (u32 i = 0; i < 3; ++i) { float v[4]; for (u32 j = 0; j < 4; ++j) v[j] = konst(matrix + 16 * i + 4 * j) * (j < 3 ? konst(sph + 4 * j) : 1.0f); p[i] = (v[0] + v[1]) + (v[2] + v[3]); }
    if (g_irqPending && rng() % 2) event();
    const u32 lit = lights(p, konst(sph + 12)), colour = rd32(mdl + 12);
    if (lit != rd32(kState)) { wr32(kState, lit); b({0x10, 0, 0, 0x10, 0x0E}); w(lit); }
    const u32 sort = R::sortOf(colour) + 1 + mdl;       // another model or sort: the whole material again
    if (sort != rd32(kState + 4)) { wr32(kState + 4, sort); for (u32 i = 0; i < 12; ++i) { b({0x61}); w(0xC0000000u + sort * 64 + i); } }
    if (colour != rd32(R::kColour)) { u8 t[10]; R::colourPacket(t, colour); pipe_.insert(pipe_.end(), t, t + 10); wr32(R::kColour, colour); }
    b({0x61}); w(rd32(kNoise)); b({0x61}); w(rd32(mdl) + rd32(kNoise + 4));
    if (kind == kMoving) { b({0x10, 0, 0, 5, 0}); w(r.normal[1]); }
    if (kind == kLong) for (u32 i = 0; i < 100; ++i) { b({0x61}); w(i); }
    for (u32 g = list; g; g = rd32(g)) for (u32 s = rd32(g + 4); s; s = rd32(s)) { u32 e = R::kEntries; for (u32 q = rd32(s + 8); q; q = rd32(q), e += 8) { wr32(e, q); *at(e + 4) = u8(colour); } b({0x40}); w(s); w(96); }
    event();                    // or after its last byte: what it left no longer holds
}
static void draw(Repeat& rep, u32 mdl, u32 colour) {    // Scatter::model
    if (rep.draw(mdl, kMat, colour)) return;
    rep.before(mdl);
    wr32(mdl + 12, colour);
    pass(mdl, kMat, 0); pass(mdl, kMat, 1);
    rep.after(mdl, kMat, colour);
}
static void world() {
    memset(mem, 0, sizeof mem);
    const auto f = [](u32 a, float v) { wr32(a, fbits(v)); };
    f(R::kLightScale, 1.5f); wr32(R::kLightState, 3); wr32(R::kLightState + 24, 8);
    u32 node = kModels + 0x10000;
    const auto fresh = [&](u32 n) { node += n; return node - n; };
    for (u32 i = 0; i < 24; ++i) {
        const u32 mdl = kModels + 64 * i, hold = fresh(16), mesh = fresh(64), sph = fresh(16), kind = i < 16 ? u32(kPlain) : i % kKinds;
        wr32(mdl, i * 7); wr32(mdl + 8, hold); wr32(hold, mesh); wr32(mesh + 0x10, sph); wr32(mesh + 0x20, kind); wr32(mesh + 0x24, 1);
        for (u32 j = 0; j < 4; ++j) f(sph + 4 * j, std::fabs(rnd(4)));
        for (u32 k = 0; k < 2; ++k) {
            if (kind != kTwice && k != i % 2) continue;
            u32 up = mesh + 4 + 4 * k;
            for (u32 g = rng() % 2 + 1; g--;) {
                const u32 a = fresh(16); wr32(up, a); up = a;
                u32 us = a + 4;
                for (u32 s = rng() % 2 + 1; s--;) { const u32 z = fresh(16); wr32(us, z); us = z; u32 uq = z + 8; for (u32 q = rng() % 4 + 1; q--;) { const u32 y = fresh(16); wr32(uq, y); uq = y; } }
            }
        }
    }
}
int main() {
    const u32 seed = u32(atoi(getenv("SEED") ? getenv("SEED") : "0"));
    static Repeat rep[2]; static std::vector<u8> after[2]; std::vector<u8> pipes[2];
    for (int way = 0; way < 2; ++way) {
        rng.seed(184 + seed); quickOn = way; pipe_.clear(); g_safepoints = 0; g_irqPending = false; memset(rare, 0, sizeof rare);
        world();
        const auto f = [](u32 a, float v) { wr32(a, fbits(v)); };
        for (u32 frame = 0; frame < 5000; ++frame) {
            if (rng() % 9 == 0) wr32(kNoise + 4, rng());    // the template changes between frames
            if (rng() % 4 == 0) {                           // and so do the lights
                const u32 n = rng() % 5 ? rng() % 24 : 0; wr32(R::kLightState + 52, n); wr32(R::kLightState + 24, 1 + rng() % 8);
                for (u32 i = 0; i < n; ++i) {
                    *at(R::kLights + 20508 + i) = u8(rng() % 60);
                    const u32 r = R::kLights + 80 * (rng() % 60) + 28; wr32(r, rng() % 5); wr32(r + 4, rng()); wr32(r + 8, rng() % 6);
                    for (u32 j = 0; j < 3; ++j) f(r + 28 + 4 * j, rnd(60)); f(r + 64, std::fabs(rnd(40)));
                }
            }
            rep[way].begin();
            u32 mdl = 0, colour = 0;
            for (u32 n = rng() % 60; n--;) {
                if (!mdl || rng() % 12 == 0) mdl = kModels + 64 * (rng() % 24);
                if (rng() % 3) colour = rng() % 9 ? rng() | (rng() % 5 ? 0xFFu : 0u) : 0xFFFFFFFFu;
                if (rng() % 3 == 0) colour |= 0xFFu;
                for (u32 i = 0; i < 12; ++i) f(kMat + 4 * i, i % 4 == 3 ? rnd(50) : rnd(2));
                if (rng() % 150 == 0) g_irqPending = true;
                draw(rep[way], mdl, colour);
            }
            rep[way].end();
        }
        pipes[way] = pipe_; after[way].assign(mem, mem + sizeof mem);
    }
    if (pipes[0] != pipes[1]) { size_t d = 0; while (d < pipes[0].size() && d < pipes[1].size() && pipes[0][d] == pipes[1][d]) ++d; printf("FAIL pipe byte %zu of %zu and %zu\n", d, pipes[0].size(), pipes[1].size()); return 1; }
    if (after[0] != after[1]) { size_t d = 0; while (after[0][d] == after[1][d]) ++d; printf("FAIL memory at offset %zX\n", d); return 1; }
    const Repeat& r = rep[1];
    printf("ok %zu pipe bytes, %u quick, %u through the pass (%u no template, %u sort, %u colour place, %u lights), %u interrupts\n", pipes[1].size(), r.quick, r.slow, r.unproven, r.otherSort, r.noColour, r.otherLights, rare[0]);
    return r.quick > 10000 && r.otherLights > 500 && r.otherSort > 500 && rare[0] > 300 ? 0 : 1;
}
"""
assert "constexpr" in matrix
with tempfile.TemporaryDirectory() as d:
    f, exe = Path(d) / "r.cpp", Path(d) / "r.exe"
    f.write_text("#define RL_NX_PCTEST 1\nstatic bool verifying() { return false; }\n#include <cstdint>\n" + code.replace("void foretell(u32 mdl, u32 colour); void compare(u32 mdl);", "void foretell(u32, u32) {} void compare(u32) {}"), encoding="utf-8")
    r = subprocess.run([CLANG, "--target=x86_64-w64-windows-gnu", "--sysroot=C:/msys64/ucrt64", "-fuse-ld=lld", "-static", "-std=c++20", "-O2", "-ffp-contract=off", "-fno-strict-aliasing",
                        "-march=x86-64-v2", "-mavx", "-w", "-I", str(root / "switch/pctest/include"), str(f), "-lpthread", "-o", str(exe)], capture_output=True, text=True)
    assert r.returncode == 0, r.stderr[:4000]

    def run(seed):
        r = subprocess.run([str(exe)], capture_output=True, text=True, env={**os.environ, "SEED": str(seed)})
        assert r.returncode == 0, f"seed {seed}: {r.returncode} {r.stdout.strip()}"
        return r.stdout.strip()

    with ThreadPoolExecutor(3) as pool:
        for line in pool.map(run, range(6)):
            print(line)
print("PASS: Stage 184 repeated models")
