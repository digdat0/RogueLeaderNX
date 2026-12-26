#!/usr/bin/env python3
"""RL-NX (Stage175) host checks: the one-pass index scan against a plain loop, with reads outside the draw caught;
the 30 s fault table stays off the SD card in normal play."""
import random
import os, re, subprocess, sys, tempfile
from pathlib import Path
ROOT = Path(__file__).resolve().parents[2]
SRC = r'''
#include "arm_neon.h"
#include "index_scan.h"
#include <cstdio>
#include <cstdlib>
#include <random>
#include <vector>
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
struct Ref { uint32_t array, offset, bytes, count; };
int main() {
    // the draw ends exactly at an unreadable page, and in a second round starts exactly after one
    SYSTEM_INFO si; GetSystemInfo(&si); const size_t pg = si.dwPageSize; DWORD old;
    uint8_t* m = (uint8_t*)VirtualAlloc(nullptr, 18 * pg, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
    VirtualProtect(m, pg, PAGE_NOACCESS, &old); VirtualProtect(m + 17 * pg, pg, PAGE_NOACCESS, &old);
    uint8_t* const lo = m + pg; uint8_t* const hi = m + 17 * pg;
    std::mt19937 g(175); long tests = 0, vec = 0, two = 0;
    for (int it = 0; it < 120000; ++it) {
        Ref refs[12]{}; unsigned n = 0, off = g() % 3 ? g() % 3 : 0, lanes = 0;
        const unsigned want = 1 + g() % (it % 7 ? 5 : 11);
        while (n < want) {
            const unsigned b = 1 + g() % 2, c = g() % 6 == 0 ? 3 : 1;
            if (lanes + c > 16) break;
            if (g() % 8 == 0) off += 1 + g() % 6; // a direct attribute in between
            refs[n] = {n, off, b, c}; off += b * c; lanes += c; ++n;
        }
        const unsigned stride = off + (g() % 4 == 0 ? g() % 5 : 0);
        const unsigned count = g() % 5 == 0 ? g() % 400 : g() % 24;
        const size_t total = size_t(stride) * count;
        const auto plan = rlnx::idxscan::makePlan(refs, n, stride);
        if (plan.lanes != lanes || plan.vector != (stride <= 16)) return printf("FAIL plan %u %u\n", plan.lanes, stride), 1;
        vec += plan.vector; two += plan.vector && lanes > 8;
        for (int side = 0; side < 2; ++side) {
            uint8_t* p = side ? lo : hi - total;
            const int kind = g() % 3; // full range, small numbers, one peak
            for (size_t i = 0; i < total; ++i) p[i] = kind == 0 ? uint8_t(g()) : kind == 1 ? uint8_t(g() % 4) : 0;
            if (kind == 2 && total) p[g() % total] = uint8_t(g());
            uint32_t got[12]; memset(got, 0xEE, sizeof got);
            rlnx::idxscan::scan(plan, p, count, stride, got);
            for (unsigned r = 0; r < n; ++r) {
                uint32_t w = 0;
                for (unsigned i = 0; i < count; ++i) for (unsigned k = 0; k < refs[r].count; ++k) {
                    const uint8_t* q = p + i * stride + refs[r].offset + k * refs[r].bytes;
                    const uint32_t v = refs[r].bytes == 1 ? q[0] : uint32_t(q[0]) << 8 | q[1];
                    if (v > w) w = v;
                }
                if (got[r] != w) return printf("FAIL stride %u count %u ref %u: %u, not %u\n", stride, count, r, got[r], w), 1;
                ++tests;
            }
        }
    }
    if (vec < 1000 || two < 100) return printf("FAIL coverage %ld %ld\n", vec, two), 1;
    printf("PASS index scan: %ld maxima, %ld vector formats, %ld of them in two halves\n", tests, vec, two);
}
'''
def layouts():
    """A cached vertex layout without its scan plan sent garbage array sizes (2026-12-23): one function fills the entries."""
    t = (ROOT / 'src/runtime/gfx/gx_bridge.cpp').read_text(encoding='utf8')
    a = t.index('void fillArrayLayout('); fill = t[a:t.index('\n}\n', a)]
    for need in ('decodeArrayLayout(', 'cached.scan =', 'cached.registers =', 'cached.valid = true'):
        if need not in fill: sys.exit(f'FAIL: fillArrayLayout lacks {need}')
    if len(re.findall(r'cached\.valid\s*=\s*true', t)) != 1 or re.search(r'decodeArrayLayout\(\s*cached', t.replace(fill, '')):
        sys.exit('FAIL: a cached layout is filled outside fillArrayLayout')
    print('PASS cached layouts always carry their scan plan')

def tile_parts():
    """Terrain groups were drawn from the wrong indices (2026-12-23): holes and floating plates on Hoth. Replays draw_tiles' arithmetic."""
    cp = (ROOT / 'extern/aurora/lib/gx/command_processor.cpp').read_text(encoding='utf8')
    a = cp.index('static u32 draw_tiles('); body = cp[a:cp.index('\n}\n', a)]
    part = re.search(r'append_tile_part\([^;{]*?texSet, ([^,]+), count\)', body).group(1)
    size = re.search(r'\{idx\.offset \+ first \* 2u, (.+?)\}, count, recWord', body).group(1).replace('2u', '2')
    if not re.search(r'return done;[^}]*?base = first;[^}]*?first \+= count;', body, re.S): sys.exit('FAIL: base does not follow a recorded draw')
    rng = random.Random(175); n = 0
    for _ in range(20000):
        counts = [6 * 4 ** rng.randrange(4) * rng.randrange(1, 9) for _ in range(rng.randrange(1, 12))]
        indices = sum(counts); first = base = 0; draw = None
        for k, count in enumerate(counts):
            if k and rng.random() < .7:  # a part: its place in the buffer as both renderers compute it
                p = eval(part, {}, dict(first=first, base=base)); n += 1
                if draw[0] + p != first or (p + count) * 2 > draw[1]: sys.exit('FAIL: a terrain group is drawn from the wrong indices')
            else:
                draw = (first, eval(size, {}, dict(first=first, indices=indices, count=count))); base = first
            first += count
    print(f'PASS terrain groups: {n} parts drawn from their own indices')

def rules():
    """The bridge drops repeated register writes and Core 0 remembers materials; both copy knowledge from regs.cpp and gx.cpp."""
    gx = ROOT / 'extern/aurora/lib/gx'
    rd = lambda n: (gx / n).read_text(encoding='utf8')
    regs, cp, cfg = rd('regs.cpp'), rd('command_processor.cpp'), rd('gx.cpp')
    def holds(kind, r):
        e = re.search(r'constexpr bool holds_%s\(uint32_t r\) \{ return (.*?); \}' % kind, rd('native_translator.hpp')).group(1)  # RL-NX (Stage190): moved there
        e = e.replace('&&', ' and ').replace('||', ' or ').replace('kXfRegs190', '0x58')
        return eval(re.sub(r'(0x[0-9A-Fa-f]+|\d+)u\b', r'\1', e), {'r': r})
    # what regs.cpp and command_processor.cpp forget on the side, or never compare, must always be forwarded
    n = 0
    for kind in ('bp', 'cp', 'xf'):
        for text in (regs, cp):
            for r in re.findall(kind + r'RegValid\.reset\((0x[0-9A-Fa-f]+)\)', text):
                n += 1
                if holds(kind, int(r, 16)): sys.exit(f'FAIL: {kind} {r} is reset on the side but the bridge drops repeats of it')
    for r in [0x52, 0x65, 0xFE]:
        if holds('bp', r): sys.exit(f'FAIL: bp {r:#x} acts on every write')
    always = re.findall(r'regs\[([^\]]+)\] = \{[^}]*alwaysHandle \*/ true\}', regs)
    if sorted(always) != ['0x52', '0x65', '0xA0 + i']: sys.exit(f'FAIL: new always-handled registers {always}: teach holds_bp/holds_cp')
    if any(holds('cp', 0xA0 + i) for i in range(16)) or any(holds('xf', r) for r in range(0x1A, 0x27)): sys.exit('FAIL: block registers')
    if n < 6: sys.exit(f'FAIL: found only {n} resets, the check no longer sees them')
    # every state field the pipeline description reads is covered by the material key, directly or by the register behind it
    a = cfg.index('void populate_pipeline_config(PipelineConfig& config, const GXState& state'); body = cfg[a:cfg.index('\n}\n', a)]
    used = set(re.findall(r'\bstate\.(\w+)', body)) | {'frontOffset', 'frontScale', 'backOffset', 'backScale'}
    covered = set("""vtxFmts vtxDesc arrays fog zFreeze tevSwapTable numTevStages tevStages numIndStages indStages colorChannelConfig numTexGens
        tcgs alphaCompare cullMode pixelFmt alphaUpdate depthFunc blendMode blendFacSrc blendFacDst blendOp dstAlpha clamp depthCompare
        depthUpdate colorUpdate frontOffset frontScale backOffset backScale""".split())
    if used - covered: sys.exit(f'FAIL: the pipeline description reads {used - covered}: add it to material_key')
    print(f'PASS {n} side resets forwarded; {len(used)} pipeline inputs in the material key')

XF = r"""
#include "arm_neon.h"
#include <algorithm>
#include <bit>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <random>
using u8 = uint8_t; using u32 = uint32_t;
#define CHECK(...)
constexpr u32 MaxPnMtx = 10, DirtyUniform = 1;
struct M { float pos[12]; float nrm[12]; };
struct State { M pnMtx[MaxPnMtx]; u32 dirty; } g_gxState;
static u32 changed;
static bool copy(u32 addr, const u8* data, u32 len, std::endian e) {
    const u32 mtxIdx = addr / 12, startOffset = addr % 12; (void)startOffset;
@BODY@
    changed = diff; return true;
}
int main() {
    std::mt19937 g(1753); long n = 0;
    for (int it = 0; it < 200000; ++it) {
        const u32 len = 1 + g() % 12, addr = (g() % 40) * 4 % 0x78; const bool big = g() & 1;
        u8 data[48]; for (u8& b : data) b = u8(g());
        u32 want[12], had[12]; std::memcpy(had, &g_gxState.pnMtx[addr / 12].pos, 48); std::memcpy(want, had, 48);
        bool same = it % 5 == 0;
        for (u32 i = 0; i < len; ++i) {
            u32 w; if (same) { w = big ? __builtin_bswap32(had[i]) : had[i]; std::memcpy(data + i * 4, &w, 4); }
            std::memcpy(&w, data + i * 4, 4); want[i] = big ? __builtin_bswap32(w) : w;
        }
        copy(addr, data, len, big ? std::endian::big : std::endian::little);
        if (std::memcmp(want, &g_gxState.pnMtx[addr / 12].pos, 48)) { std::printf("FAIL matrix write of %u words changed other words\n", len); return 1; }
        if ((changed != 0) != (std::memcmp(want, had, 48) != 0)) { std::puts("FAIL matrix change not noticed"); return 1; }
        ++n;
    }
    std::printf("PASS matrix writes: %ld of 1 to 12 words touch exactly the words sent\n", n);
}
"""
def matrices(env):
    """Hoth's tiles write 4 or 8 words of a matrix; a fixed 12 (Stage 103 to 174) showed flickering squares of the wrong rock."""
    t = (ROOT / 'extern/aurora/lib/gx/regs.cpp').read_text(encoding='utf8')
    a = t.index('if (addr < 0x78) {', t.index('bool copy_xf_data(')); a = t.index('    len = std::min(len, 12u);', a) if '    len = std::min(len, 12u);' in t[a:a+2500] else t.index('    u32* flat', a)
    b = re.search(r'\n    if \(diff', t[a:]).start() + a
    with tempfile.TemporaryDirectory() as d:
        for neon in (True, False):  # the Switch's vector loops, and the plain ones
            c = Path(d, 'x.cpp'); c.write_text(XF.replace('@BODY@', t[a:b])); e = Path(d, f'x{neon}.exe')
            subprocess.run(['C:/Program Files/LLVM/bin/clang++.exe', '--target=x86_64-w64-windows-gnu', '--sysroot=C:/msys64/ucrt64', '-fuse-ld=lld',
                            '-std=c++20', '-static', '-O2', '-DRL_NX_PCTEST=1', *(['-DRL_NX_PC_NEON=1'] if neon else []),
                            '-I', str(ROOT / 'switch/pctest/include'), str(c), '-o', str(e)], check=True, env=env)
            subprocess.run([str(e)], check=True, env=env)


def main():
    env = dict(os.environ, PATH='C:/msys64/ucrt64/bin' + os.pathsep + os.environ['PATH'])
    with tempfile.TemporaryDirectory() as d:
        c = Path(d, 't.cpp'); c.write_text(SRC); e = Path(d, 't.exe')
        subprocess.run(['C:/Program Files/LLVM/bin/clang++.exe', '--target=x86_64-w64-windows-gnu', '--sysroot=C:/msys64/ucrt64',
                        '-fuse-ld=lld', '-std=c++20', '-static', '-O2', '-DRL_NX_PCTEST=1',
                        '-I', str(ROOT / 'switch/pctest/include'), '-I', str(ROOT / 'src/runtime/gfx'), str(c), '-o', str(e)], check=True, env=env)
        subprocess.run([str(e)], check=True, env=env)
    t = (ROOT / 'src/runtime/memory_switch.cpp').read_text(encoding='utf8')
    a, b = t.index('void fmFrame() {'), t.index('logs/fmcensus.txt', t.index('void fmFrame() {'))
    if 'if (!g_vmCensus) return;' not in t[a:b]: sys.exit('FAIL: the fault table is written during play again')
    print('PASS fault table stays off the card unless VM CENSUS is on')
    matrices(env)
    layouts()
    tile_parts()
    rules()
main()
