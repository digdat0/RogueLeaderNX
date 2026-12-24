"""RL-NX Stage 177. Terrain buffers on 32-byte lines, submission timeouts waited out, a heap reserve, four upload buffers."""
from pathlib import Path
import re
import subprocess
import tempfile

root = Path(__file__).resolve().parents[2]
game = (root / "src/runtime/hle_game.cpp").read_text(encoding="utf8")
room = int(re.search(r"kTerrainRoom = (\d+)u;", game).group(1))
aligned = re.search(r"constexpr u32 terrainRoomAligned\(u32 vertices\) \{.*?\}", game).group(0)
for n in (room, 28000, 16448):  # ours and the game's own: all three 11-byte buffers start on a cache line
    assert all(n * 11 * k % 32 == 0 for k in range(3)), n
assert 65535 * 11 % 32  # what 1.0.0 shipped
assert game.count("terrainRoomAligned(u32(strtoul(") == 1

# four upload buffers with two generations: the one written again was last read >= kFrames frames ago
frame = (root / "extern/aurora/lib/gfx/frame.hpp").read_text(encoding="utf8")
slots = int(re.search(r"FrameSlotCount = (\d+);", frame).group(1))
staging = slots + int(re.search(r"StagingBufferCount = FrameSlotCount \+ (\d+);", frame).group(1))
frames = int(re.search(r"kFrames = (\d+);", (root / "switch/deko/dk.h").read_text(encoding="utf8")).group(1))
assert staging > frames and staging > slots, (staging, frames, slots)

memory = (root / "switch/deko/memory.cpp").read_text(encoding="utf8")
fits = memory.split("uint32_t chunk_size_that_fits(", 1)[1].split("\n}", 1)[0]
assert 'asm volatile("" : "+r"(rest)' in fits
diag = (root / "switch/deko/host/gpu_submit_diagnostics.cpp").read_text(encoding="utf8")
assert "wait_out_timeout(channel, __real_nvGpuChannelKickoff(channel))" in diag

code = r"""
#include <algorithm>
#include <cassert>
#include <cstdint>
#include "switch/deko/host/submit_retry.h"
#include "switch/src/heap_reserve.h"
using u32 = uint32_t;
ALIGNED
using namespace rlnx::submit;
struct Sim { uint64_t t = 0; unsigned calls = 0, failures; bool error = false; u32 after = 0; };
static u32 run(Sim& s, u32 first, unsigned& tries) {
    return retry(first, [&] { ++s.calls; s.t += 1000000; return s.calls < s.failures ? kTimeout : s.after; },
                 [&] { return s.error; }, [&] { return s.t; }, [&](uint64_t ns) { s.t += ns; }, tries);
}
int main() {
    for (u32 v = 0; v < 70000; ++v) { const u32 r = terrainRoomAligned(v); assert(r <= 65535 && r <= v && r * 11 % 32 == 0); }
    unsigned tries;
    { Sim s{.failures = 1}; assert(run(s, 0, tries) == 0 && !s.calls && !tries); }                 // success: untouched
    { Sim s{.failures = 1}; assert(run(s, 0x1234, tries) == 0x1234 && !s.calls); }                 // another failure: untouched
    { Sim s{.failures = 5}; assert(run(s, kTimeout, tries) == 0 && s.calls == 5 && tries == 5); }  // the GPU catches up
    { Sim s{.failures = 5, .after = 0x99}; assert(run(s, kTimeout, tries) == 0x99 && s.calls == 5); }
    { Sim s{.failures = 5, .error = true}; assert(run(s, kTimeout, tries) == kTimeout && !s.calls); }  // a GPU fault
    { Sim s{.failures = ~0u}; assert(run(s, kTimeout, tries) == kTimeout && s.t >= kGiveUpNs && s.t < kGiveUpNs + 10000000); }
    rlnx::HeapReserve r;
    assert(!r.release() && !r.taken);
    assert(r.arm() && r.arm() && r.armed());
    assert(r.release() && r.taken.exchange(false) && !r.armed() && !r.release() && !r.taken);  // given back once, no endless loop
    assert(r.arm() && r.release());
}
""".replace("ALIGNED", aligned.replace("std::min(vertices", "std::min<u32>(vertices"))
with tempfile.TemporaryDirectory() as d:
    src, exe = Path(d) / "t.cpp", Path(d) / "t.exe"
    src.write_text(code, encoding="utf8")
    subprocess.run(["C:/msys64/ucrt64/bin/g++", "-std=c++20", "-O2", "-Wall", "-Wextra", f"-I{root}", str(src), "-o", str(exe)], check=True)
    subprocess.run([str(exe)], check=True)
print("Stage 177 ok")
