#!/usr/bin/env python3
"""RL-NX (Stage173): the frame packet's StableList, the growing vertex arrays and the terrain job queue. The code under test is
cut out of the sources, not retyped."""
import re, subprocess, sys, tempfile
from pathlib import Path
R = Path(__file__).resolve().parents[2]
rd = lambda p: (R / p).read_text(encoding='utf-8')
def cut(s, a, b):
    i = s.index(a); return s[i:s.index(b, i)]
fp, cp, tb = rd('extern/aurora/lib/gfx/frame_packet.hpp'), rd('extern/aurora/lib/gx/command_processor.cpp'), rd('src/runtime/hle_terrain_build.cpp')
stable = cut(fp, 'template <class T, uint32_t ChunkSize = 512', '// RL-NX (Stage173): the rest of a terrain tile draw')
grow = cut(cp, 'struct GrowingArray {', 'inline gfx::Range push_storage_dedup(')
probe = re.search(r'^[^\n]*probe_array_3pt\(.*?^}\n', cp, re.S | re.M).group(0)
queue = cut(tb, 'std::atomic<u64> s_ticket{0};', 'std::atomic<u64> s_stats[6]{}') + 'std::atomic<u64> s_stats[6]{};\n' + cut(tb, 'bool takeRow(int who) {', '#ifdef __SWITCH__\nUEvent s_work;')
src = r'''
#include <array>
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <memory>
#include <random>
#include <thread>
#include <vector>
#include <algorithm>
using u8=uint8_t; using u16=uint16_t; using u32=uint32_t; using u64=uint64_t; using s32=int32_t;
#define CHECK(x) do { if (!(x)) { printf("FAIL line %d: %s\n", __LINE__, #x); return 1; } } while (0)
#define UNLIKELY
''' + stable + r'''
namespace gfx { struct Range { uint32_t offset=0, size=0; };
static std::vector<u8> stage(64u << 20); static uint32_t used=0; static uint32_t closedBelow=0; static bool full=false;
static uint8_t* reserve_storage(size_t n, Range& r) { used=(used+15u)&~15u; if (full || used+n>stage.size()) return nullptr; r={used,uint32_t(n)}; used+=uint32_t(n); return stage.data()+r.offset; }
static bool storage_open(uint32_t o) { return o>=closedBelow; } }
static void rlnxTerrainWait(const void*, size_t) {}
''' + probe + grow + r'''
struct Env {}; struct Row { u32 offset, id; };
static Env s_env; constexpr u32 kMaxRows = 4096; static Row s_rows[kMaxRows]; static u8* s_target;
static void buildRow(const Env&, const Row& r, u8* out) { static std::atomic<u32> calls{0};
  const u32 k = calls++; // now and then a builder is interrupted halfway: the others must not wait for it, and it writes the same bytes late
  for (int i = 0; i < 64; ++i) { if (i == 32 && k % 97 == 0) std::this_thread::sleep_for(std::chrono::microseconds(200)); __atomic_store_n(out + i, u8(r.id), __ATOMIC_RELAXED); } }
''' + queue + r'''
static int lists() {
  struct V { u32 a, b; };
  for (int round = 0; round < 40; ++round) {
    static StableList<V> l; l.clear(); std::atomic<int> bad{0};
    std::thread r([&] { for (u32 seen = 0; seen < 60000;) { const u32 n = l.size(); for (; seen < n; ++seen) if (l[seen].a != seen || l[seen].b != ~seen) bad++; } });
    for (u32 i = 0; i < 60000; ++i) CHECK(l.push_back({i, ~i}));
    r.join(); CHECK(!bad);
  }
  static StableList<int, 4, 2> s; for (int i = 0; i < 8; ++i) CHECK(s.push_back(i)); CHECK(!s.push_back(9)); CHECK(s.size() == 8);
  return 0;
}
static int arrays() {
  std::mt19937 rng(173); std::vector<u8> mem(4u << 20); for (auto& b : mem) b = u8(rng());
  struct Sent { u32 at, size, off; std::vector<u8> want; };
  for (int frame = 0; frame < 600; ++frame) {
    gfx::used = gfx::closedBelow = 0; forget_growing_arrays(); std::vector<Sent> sent; u32 epoch = 1;
    const u32 base = (rng() % 3) * 0x100000u; u32 size = kGrowingMin + rng() % 5000;
    for (int step = 0; step < 24; ++step) {
      switch (rng() % 6) {
        case 0: case 1: { const u32 n = rng() % 20000; for (u32 k = 0; k < n; ++k) mem[base + size + k] = u8(rng()); size += n; ++epoch; break; } // the game appends
        case 2: mem[base + rng() % size] ^= 0x5A; ++epoch; break;      // and sometimes changes what was sent
        case 3: gfx::closedBelow = gfx::used; break;                   // a pass captured the buffer
        default: break; }
      const u32 at = base + (u32[]){0, 3, 4, 8}[rng() % 4], n = size - 8; gfx::Range r;
      if (!push_growing(mem.data() + at, n, epoch, r)) continue;
      CHECK(r.size == n && !memcmp(gfx::stage.data() + r.offset, mem.data() + at, n));
      if (step % 5 == 0) sent.push_back({at, n, r.offset, {mem.begin() + at, mem.begin() + at + n}});
    }
    for (auto& s : sent) CHECK(!memcmp(gfx::stage.data() + s.off, s.want.data(), s.size)); // earlier draws keep their bytes
  }
  gfx::full = true; forget_growing_arrays(); gfx::Range r; CHECK(!push_growing(mem.data(), 40000, 99, r)); return 0;
}
static int jobs() {
  static std::vector<u8> buf(4096 * 64); s_target = buf.data(); std::atomic<bool> stop{false}; std::atomic<int> bad{0};
  std::atomic<u32> expect{0};
  std::vector<std::thread> t;
  t.emplace_back([&] { while (!stop) if (!takeRow(0)) std::this_thread::yield(); });
  t.emplace_back([&] { while (!stop) { const bool open = s_begin.load(); const u64 was = s_ticket.load() >> 32; waitRows(); s_again.fetch_add(1);
    if (open && s_begin.load() && was == s_ticket.load() >> 32) { // still the build it waited for
      const u32 n = expect; for (u32 i = 0; i < n; ++i) for (int k = 0; k < 64; k += 21) if (buf[i * 64 + k] != u8(i + (s_ticket.load() >> 32))) bad++; }
    s_again.fetch_sub(1); std::this_thread::yield(); } });
  std::mt19937 rng(9);
  for (int build = 1; build < 30000; ++build) {
    finishBuild(); const u32 rows = 1 + rng() % 200;
    CHECK(s_begin.load() == 0);
    if (build > 1) for (u32 i = 0; i < expect; ++i) for (int k = 0; k < 64; k += 21) if (buf[i * 64 + k] != u8(i + build - 1)) bad++;
    CHECK(!bad);
    std::fill(buf.begin(), buf.begin() + rows * 64, 0);
    for (u32 i = 0; i < rows; ++i) s_rows[i] = {i * 64, i + u32(build)};
    expect = rows; s_done.store(0, std::memory_order_relaxed); s_end.store(1);
    const u64 b = (s_ticket.load(std::memory_order_relaxed) >> 32) + 1u; s_ticket.store((b << 32) | (u64(rows) << 16), std::memory_order_seq_cst); s_begin.store(1);
    if (rng() % 3 == 0) std::this_thread::yield();
  }
  finishBuild(); stop = true; for (auto& x : t) x.join(); return 0;
}
int main() { setvbuf(stdout, nullptr, _IONBF, 0); if (lists()) return 1; puts("PASS stable list"); if (arrays()) return 1; puts("PASS growing arrays"); if (jobs()) return 1; puts("PASS terrain job queue"); return 0; }
'''
with tempfile.TemporaryDirectory() as d:
    f = Path(d) / 't.cpp'; f.write_text(src)
    r = subprocess.run(['C:/Program Files/LLVM/bin/clang++.exe', '--target=x86_64-w64-windows-gnu', '--sysroot=C:/msys64/ucrt64', '-fuse-ld=lld', '-std=c++20', '-O2', '-static', '-pthread', '-Wno-everything', str(f), '-o', str(Path(d) / 't.exe')], capture_output=True, text=True)
    if r.returncode: sys.exit(r.stderr[:3000])
    r = subprocess.run([str(Path(d) / 't.exe')], capture_output=True, text=True, timeout=100); print(r.stdout.strip()); sys.exit(f"exit code {r.returncode & 0xffffffff:#x} {r.stderr[:500]}" if r.returncode else 0)
