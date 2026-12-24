"""RL-NX Stage 171. Regressions from the 4949 flight: endless texture pins, stuck 2D mode, stale matrices, chunk sizes."""
from pathlib import Path
import re, subprocess, tempfile

root = Path(__file__).resolve().parents[2]
tex = (root / "extern/aurora/lib/gx/texture.cpp").read_text(encoding="utf8")
bridge = (root / "src/runtime/gfx/gx_bridge.cpp").read_text(encoding="utf8")
memory = (root / "switch/deko/memory.cpp").read_text(encoding="utf8")

# one shared colour snapshot is only right while the menu seams are its single user and draw with it at once
users = [p for d in ("src", "switch/src", "extern/aurora/lib") for p in (root / d).rglob("*.cpp") if re.search(r"(?<![\w:])aurora::gfx::resolve_pass\(", p.read_text(encoding="utf8", errors="replace"))]
assert [p.name for p in users] == ["gx_bridge.cpp"], users
assert bridge.count("aurora::gfx::resolve_pass(") == 1
# every fast draw path that tests the "all 2D" window must also test the mode Aurora is still in
for m in re.finditer(r"s_screenSpaceAllWindow (\|\||&&) ", bridge.replace("!s_screenSpaceAllWindow", "s_screenSpaceAllWindow")):
    line = bridge.replace("!s_screenSpaceAllWindow", "s_screenSpaceAllWindow")[m.start():m.start() + 160]
    assert "s_screenSpaceSent" in line and "s_fillSent" in line, line
# matrix copies skipped by the fast paths come back for the code that reads them
assert bridge.count("s_menuTiling || s_shadowMtx || s_boundsOn") == 3
assert "std::erase_if(s_genPinnedRefs" in tex
# groups of fallback passes own their textures: never in the cache that keeps them for 240-360 frames
gx = (root / "extern/aurora/lib/gx/gx.cpp").read_text(encoding="utf8")
at = gx.index("wgpu::BindGroup fallback_bind_group_for_direct(uint32_t id)"); body = gx[at:gx.index("\n}\n", at)]
assert "bind_group_ref(" not in body and "set.views == ts->views" in body

# the pin rule itself: random binds, evictions and frames; a bound texture is never freed, the list stays short
model = r"""
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <memory>
#include <random>
#include <vector>
struct Pin { std::shared_ptr<int> handle; uint64_t frame; };
int main() {
    std::mt19937 g(171); std::vector<Pin> pins; constexpr uint64_t PinFrames = 4;
    struct Way { int id = -1, ver = 0; std::shared_ptr<int> ref; } mru[4][2]; int next[4]{};
    int* raw[8]{}; std::weak_ptr<int> watch[8]; std::shared_ptr<int> own[8]; int version[64]{}; size_t most = 0;
    for (uint64_t frame = 1; frame < 60000; frame++) {
        std::erase_if(pins, [&](const Pin& p) {
            if (frame - p.frame <= PinFrames) return false;
            for (int* r : raw) if (r == p.handle.get()) return false;
            return true; });
        for (int d = 0; d < 6; d++) {
            const int slot = g() % 8, id = g() % 64; if (id < 8) version[id]++;   // eight video planes
            auto& set = mru[id % 4]; bool hit = false;
            for (auto& w : set) if (w.id == id && w.ver == version[id]) { raw[slot] = w.ref.get(); watch[slot] = w.ref; hit = true; break; }
            if (!hit) {
                auto h = std::make_shared<int>(id); pins.push_back({h, frame});
                auto& v = set[next[id % 4]]; next[id % 4] ^= 1;
                if (v.ref) pins.push_back({std::move(v.ref), frame});
                v = {id, version[id], h}; raw[slot] = h.get(); watch[slot] = h; own[slot] = h;
            }
            for (int i = 0; i < 8; i++) assert(!raw[i] || !watch[i].expired());  // nothing bound was freed
        }
        most = std::max(most, pins.size());
    }
    assert(most < 100); printf("most pins %zu\n", most);
}
"""
start = memory.index("uint32_t chunk_size_that_fits("); fn = memory[start:memory.index("\n}\n", start) + 3]
chunk = r"""
#include <algorithm>
#include <atomic>
#include <cassert>
#include <cstdint>
#include <cstdlib>
#define DK_MEMBLOCK_ALIGNMENT 0x1000u
static uint32_t room, held; static size_t sizes[8]; static int live;  // a heap of `room` bytes
static void* take(size_t n) { if (held + n > room) return nullptr; held += n; sizes[live] = n; return &sizes[live++]; }
static void give(void* p) { if (p) { held -= *static_cast<size_t*>(p); --live; } }
#define memalign(a, n) take(n)
#define malloc(n) take(n)
#define free(p) give(p)
constexpr size_t kHeapKeep = 48u << 20;
static uint32_t align_up(uint32_t v, uint32_t a) { return (v + a - 1) & ~(a - 1); }
#define dklog(...) (void)0
std::atomic<int> g_lowImageMemory{0};
""" + fn + r"""
int main() {
    const uint32_t M = 1u << 20;
    room = 80 * M; assert(chunk_size_that_fits(32 * M, 2 * M) == 32 * M && !g_lowImageMemory);
    // RL-NX (Stage177): a chunk that would leave less than kHeapKeep is not taken whole, and the caches are told
    room = 79 * M; assert(chunk_size_that_fits(32 * M, 2 * M) == 4 * M && g_lowImageMemory.exchange(0));
    room = 79 * M; assert(chunk_size_that_fits(32 * M, 9 * M) == 9 * M && g_lowImageMemory.exchange(0));
    room = 9 * M;  assert(chunk_size_that_fits(32 * M, 2 * M) == 4 * M && g_lowImageMemory);
    room = 3 * M;  assert(chunk_size_that_fits(32 * M, 3 * M) == 3 * M);
    room = 1 * M;  assert(chunk_size_that_fits(32 * M, 3 * M) == 3 * M);  // hopeless: deko3d reports it
    assert(!held && !live);
}
"""
with tempfile.TemporaryDirectory() as d:
    for name, code in (("model", model), ("chunk", chunk)):
        src = Path(d) / f"{name}.cpp"; src.write_text(code); exe = Path(d) / f"{name}.exe"
        subprocess.run(["g++", "-std=c++20", "-O1", "-Wall", str(src), "-o", str(exe)], check=True)
        subprocess.run([str(exe)], check=True)
print("stage171 PASS")
