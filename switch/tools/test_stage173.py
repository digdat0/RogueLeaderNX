#!/usr/bin/env python3
"""RL-NX (Stage173): terrain tile packets (extern/aurora/lib/gx/tile_packet.hpp) against the shipped strip path.
The strip writer and the strip-to-triangle function are cut out of the sources, not retyped."""
import re, subprocess, sys, tempfile
from pathlib import Path
R = Path(__file__).resolve().parents[2]
cp = (R / 'extern/aurora/lib/gx/command_processor.cpp').read_text(encoding='utf-8')
cul = (R / 'src/runtime/hle_hot_culling.cpp').read_text(encoding='utf-8')
idx = re.search(r'^u32 write_idx_direct\(.*?^}\n', cp, re.S | re.M).group(0)
grid = re.search(r'^template<unsigned Rows, unsigned Pairs, bool Advance=true>\nstatic inline void writeGrid140Raw.*?^}\n', cul, re.S | re.M).group(0)
src = r'''
#include <cstdio>
#include <vector>
#include <random>
#include "arm_neon.h"
#include "gx/tile_packet.hpp"
using u8=uint8_t; using u16=uint16_t; using u32=uint32_t; using u64=uint64_t; using u8=uint8_t;
#define UNLIKELY
#define FATAL(...) __builtin_trap()
enum GXPrimitive { GX_TRIANGLESTRIP=0x98, GX_TRIANGLEFAN=0xA0, GX_QUADS=0x80, GX_TRIANGLES=0x90, GX_LINES=0xA8, GX_LINESTRIP=0xB0, GX_POINTS=0xB8 };
''' + idx + grid + r'''
using namespace rlnx::tiles;
#define CHECK(x) do { if (!(x)) { printf("FAIL line %d: %s\n", __LINE__, #x); return 1; } } while (0)
static void strips(u8* out, u32 kind, u32 first, u32 step) {
  switch (kind) { case 3: writeGrid140Raw<8,9>(out,first,step); break; case 2: writeGrid140Raw<4,5>(out,first,step); break;
    case 1: writeGrid140Raw<2,3>(out,first,step); break; default: writeGrid140Raw<1,2,false>(out,first,step); }
}
int main() {
  std::mt19937 rng(173);
  for (int round = 0; round < 20000; ++round) {
    std::vector<u8> pk(16); Header h{kOpcode, u8(1 + rng() % 5), 0, 0x84u + 12u * (rng() % 8), 0x3F800000u, 0};
    std::vector<Group> gs(h.groups); std::vector<Tile> ts;
    for (auto& g : gs) { g = {rng() % 4 ? 0x94000000u | (rng() & 0xFFFFFF) : 0, 1 + rng() % 20};
      for (u32 k = 0; k < g.count; ++k) { Tile t{u32(rng()), u32(rng()), 0, u16(rng() % 600), rng() % 4}; t.first = u16(rng() % 60000); while (max_index(t) > 65535) t.first /= 2; ts.push_back(t); } }
    h.tiles = u16(ts.size()); CHECK(ts.size() <= kMaxTiles);
    memcpy(pk.data(), &h, 16); auto add = [&](const void* p, size_t n) { pk.insert(pk.end(), (const u8*)p, (const u8*)p + n); };
    add(gs.data(), gs.size() * 8); add(ts.data(), ts.size() * 16);
    CHECK(pk.size() == bytes(pk.data()));
    // expansion: texture and matrix commands, then exactly the shipped writer's strips
    size_t n = 0, g = 0, in = 0; int bad = 0;
    expand(pk.data(), [&](const u8* p, u32 len) {
      const Tile& t = ts[n++]; const u8* q = p;
      if (in == 0 && gs[g].bp) { u32 v; memcpy(&v, q + 1, 4); if (q[0] != 0x61 || __builtin_bswap32(v) != gs[g].bp) bad++; q += 5; }
      u32 w[9]; memcpy(w, q + 1, 36); for (auto& x : w) x = __builtin_bswap32(x);
      const u32 want[9] = {0x70000u | h.xfReg, h.one, h.zero, h.zero, t.tx, h.zero, h.zero, h.one, t.ty};
      if (q[0] != 0x10 || memcmp(w, want, 36)) bad++;
      q += 37; u8 ref[8 * 147]; strips(ref, t.kind, t.first, t.step);
      if (q + strip_bytes(t.kind) != p + len || memcmp(q, ref, strip_bytes(t.kind))) bad++;
      if (++in == gs[g].count) { in = 0; ++g; }
    });
    CHECK(!bad && n == ts.size() && g == gs.size());
    // triangles: what the shader computes from the indices equals the strips' triangles, in order
    if (round < 3000) for (u32 i = 0; i < ts.size(); ++i) {
      const Tile& t = ts[i]; u16 a[384], b[64]; CHECK(write_indices(a, i, t.kind) == a + index_count(t.kind));
      u8 ref[8 * 147]; strips(ref, t.kind, t.first, t.step); const u32 s = side(t.kind), vn = 2 * (s + 1); u32 at = 0, top = 0;
      for (u32 r = 0; r < s; ++r) { const u32 c = write_idx_direct(b, GX_TRIANGLESTRIP, 0, u16(vn));
        for (u32 j = 0; j < c; ++j, ++at) { const u8* v = ref + r * (3 + vn * 8) + 3 + b[j] * 8; const u32 e = (u32(v[0]) << 8) | v[1];
          const u32 x = a[at]; CHECK((x >> 8) == i); const u32 f = t.first | (u32(t.step) << 16);
          CHECK((f & 0xFFFF) + ((x >> 4) & 15) * (f >> 16) + (x & 15) == e); if (e > top) top = e; } }
      CHECK(at == index_count(t.kind)); CHECK(top == max_index(t));
    }
  }
  puts("PASS tile packets"); return 0;
}
'''
with tempfile.TemporaryDirectory() as d:
    f = Path(d) / 't.cpp'; f.write_text(src)
    r = subprocess.run(['C:/Program Files/LLVM/bin/clang++.exe', '--target=x86_64-w64-windows-gnu', '--sysroot=C:/msys64/ucrt64', '-fuse-ld=lld', '-std=c++20', '-O2', '-static', '-pthread', '-I', str(R / 'switch/pctest/include'),
                        '-I', str(R / 'extern/aurora/lib'), str(f), '-o', str(Path(d) / 't.exe')], capture_output=True, text=True)
    if r.returncode: sys.exit(r.stderr[:3000])
    r = subprocess.run([str(Path(d) / 't.exe')], capture_output=True, text=True); print(r.stdout.strip()); sys.exit(r.returncode)
