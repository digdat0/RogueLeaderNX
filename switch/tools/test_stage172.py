"""RL-NX Stage 172. Bounded matrix lookups, waits for overlapped FIFO pieces only, staging slots in turn."""
from pathlib import Path
import re, subprocess, tempfile

root = Path(__file__).resolve().parents[2]
rd = lambda p: (root / p).read_text(encoding="utf8").replace("\r\n", "\n")
shader, uber, cp = rd("extern/aurora/lib/gx/shader.cpp"), rd("extern/aurora/lib/gx/uber.cpp"), rd("extern/aurora/lib/gx/command_processor.cpp")
fifo, worker, res = rd("src/runtime/hw/gx_fifo.cpp"), rd("extern/aurora/lib/gfx/render_worker.cpp"), rd("extern/aurora/lib/gfx/resources.hpp")

words = int(re.search(r"StorageBufferSize = (\d+)", res)[1]) // 4
assert words == 5242880
for s in (shader, uber):  # the fog bound is a literal inside the shader text
    assert "abuf[min(imm.fog_range_base + u32(in.pos.x), 5242879u)]" in s and "abuf[imm." not in s
at = shader.index("fn pool_mtx("); body = shader[at:at + 1400]
for want in ("let bb = min(ubuf.mtx_idx[7u].w, {}u);", "o = abuf[bb + min(min((vidx >> 2u) + 1u, head >> 8u), 32767u)];", "o = min(o, {}u);", "kStorageWords - 0x8000u, kStorageWords - 12u"):
    assert want in body, want
# no draw may grow a finished table; every path that adds vertices closes an open one first
assert cp.count("has_fixed_table(") == 3 and "lastFlushedDraw" not in cp
for m in re.finditer(r"gfx::push_indices\((?:indices\.data|indexData\.data)", cp):
    assert "flush_mtx_batch();" in cp[max(0, m.start() - 300):m.start()], cp[m.start() - 100:m.start() + 60]
assert "#define RL_NX_ARRAY_CENSUS" not in cp, "diagnostic census left on"

a, b = fifo.index("inline void mem1SpanPrune("), fifo.index("u32 cpLagRp() {")
c, d = fifo.index("// RL-NX (Stage172): waits by reason"), fifo.index("GxChunkSink s_chunkSink")
decl = re.search(r"struct \w*Span\w* *\{[^}]*\};", fifo)
caps = "\n".join(re.findall(r"^ *constexpr u32 kMem1(?:SpanCap|PieceBytes) = \d+;", fifo, re.M)); assert caps.count("kMem1") == 2
split = fifo[fifo.index("u64 pos = 0;\n                    for (u32 at = 0; at < n;)"):fifo.index("cpLagPushPos(s_cpRp, pos);")]
pool = worker[worker.index("std::optional<size_t> FrameSlotPool::try_acquire()"):]; pool = pool[:pool.index("\n}\n") + 3]
pay = fifo[fifo.index("static bool s_readOffOwed"):fifo.index("extern \"C\" void rlnxWait172(")]
off = fifo[fifo.index("if ((old & CR_READ) && !(v & CR_READ)) {"):]; off = off[:off.index("s_cpCr = v;")]
# only the control and breakpoint registers may leave the wait owed
assert "if (off != 0x02 && off != 0x3C && off != 0x3E) payReadOff();" in fifo and "if (off != 0x02) payReadOff();" in fifo
assert fifo[fifo.index("void gxPiWrite("):][:80].count("payReadOff();") == 1
rec = rd("extern/aurora/lib/gfx/recording.cpp"); copy = rec[rec.index("static void prefetching_copy("):rec.index("static void upload_copy(")]
model = r"""
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <mutex>
#include <optional>
#include <random>
#include <vector>
using u32 = uint32_t; using u64 = uint64_t; using std::size_t;
static u64 rlPmTick() { return 0; }
""" + caps + r"""
struct Sp { u64 pos; u32 start, end; } s_mem1Spans[kMem1SpanCap]; u32 s_mem1SpanHead = 0, s_mem1SpanCount = 0;
u64 consumed = 0, written = 0, waited = 0; int drains = 0;
u64 readPos() { return consumed; }
void drainAll() { consumed = written; drains++; }
void waitTo(u64 p) { assert(p <= written); if (p > consumed) consumed = p; waited = p; }
u64 (*s_gpReadPos)() = readPos; void (*s_gpDrainBridge)() = drainAll;
struct Live { u64 pos; u32 a, b; }; std::vector<Live> live;
u64 rlnxBridgeAppendMem1Span(u32 off, u32 len) { written += 12; live.push_back({written, off, off + len}); return written; }
""" + fifo[a:b] + fifo[c:d] + r"""
u64 split(u32 oldRp, u32 n) {
    """ + split + r"""
    return pos;
}
class FrameSlotPool { public: FrameSlotPool(size_t n, bool t) : m_freeSlots(n, true), m_takeTurns(t) {}
    std::optional<size_t> try_acquire(); std::mutex m_mutex; std::vector<bool> m_freeSlots; const bool m_takeTurns; size_t m_next = 0; };
""" + pool + r"""
constexpr int CR_READ = 1;
""" + pay + r"""
void cr(int old, int v) { """ + off + r""" }
struct uint8x16_t { uint8_t b[16]; };
uint8x16_t vld1q_u8(const uint8_t* p) { uint8x16_t v; __builtin_memcpy(&v, p, 16); return v; }
void vst1q_u8(uint8_t* p, uint8x16_t v) { __builtin_memcpy(p, &v, 16); }
""" + copy + r"""
constexpr u32 W = 5242880;
u32 head_index(u32 bb) { return bb < W - 0x8000 ? bb : W - 0x8000; }
int main() {
    s_gpWaitPos = waitTo; std::mt19937 g(172); size_t partial = 0;
    for (int i = 0; i < 400000; i++) {
        if (g() % 3 == 0) {
            const u32 at = (g() % 2048) * 32, n = 256 + (g() % 6000) * 32; const size_t before = live.size(); const u64 pos = split(at, n);
            u32 x = at; for (size_t k = before; k < live.size(); k++) { assert(live[k].a == x && live[k].b > x && live[k].b - x <= kMem1PieceBytes + 256); x = live[k].b; }
            assert(x == at + n && pos == written && s_mem1SpanCount <= kMem1SpanCap);
        } else if (g() % 3 == 0 && consumed < written) consumed += 12 * (1 + g() % ((written - consumed) / 12));
        else {
            const u32 wp = (g() % 9000) * 32; u64 need = 0; std::erase_if(live, [](auto& l) { return l.pos <= consumed; });
            for (auto& l : live) if (wp < l.b && wp + 32 > l.a) need = l.pos;   // newest piece that would be overwritten
            const u64 had = consumed; mem1SpanGuard(wp, 32);
            assert(consumed == (need > had ? need : had)); partial += need > had && consumed < written;
        }
    }
    assert(drains == 0 && partial > 1000);
    mem1SpanDrain(); assert(s_mem1SpanCount == 0 && consumed == written);
    // breakpoint move: no wait, the pieces stay guarded. Anything else while reading is off: a full wait first.
    split(0, 200000); const u64 c0 = consumed; cr(1, 0); assert(s_readOffOwed); cr(0, 0); assert(s_readOffOwed); cr(0, 1);
    assert(!s_readOffOwed && consumed == c0 && s_mem1SpanCount && s_readOffKept == 1); payReadOff(); assert(consumed == c0);
    mem1SpanGuard(150016, 32); assert(consumed > c0 && consumed < written);
    cr(1, 0); payReadOff(); assert(consumed == written && !s_mem1SpanCount && !s_readOffOwed); cr(1, 0); assert(!s_readOffOwed);
    std::vector<uint8_t> from(9000), to(9100);
    for (auto& x : from) x = uint8_t(g());
    for (int i = 0; i < 20000; i++) { const size_t n = 64 + g() % 8000, a = g() % 900; std::fill(to.begin(), to.end(), 0xEE);
        prefetching_copy(to.data() + 50, from.data() + a, n);
        assert(!__builtin_memcmp(to.data() + 50, from.data() + a, n) && to[49] == 0xEE && to[50 + n] == 0xEE); }
    // lookups: any bits stay inside the buffer, a valid table gives the old answer
    std::uniform_int_distribution<u32> any;
    for (int i = 0; i < 2000000; i++) {
        const u32 bb = head_index(any(g)), vidx = g() % 3 ? g() & 0xffff : any(g), head = any(g);
        u32 k = (vidx >> 2) + 1; if ((head >> 8) < k) k = head >> 8; if (k > 32767) k = 32767; assert(u64(bb) + k < W);
        const u32 o = any(g), c = o < W - 12 ? o : W - 12; assert(c + 11 < W);
        const u32 entries = 1 + g() % 4096, v = g() % (entries * 4), h = (g() % 31) | entries << 8;
        u32 q = (v >> 2) + 1; if ((h >> 8) < q) q = h >> 8; assert(q == (v >> 2) + 1 && (h & 255) < 31);
    }
    FrameSlotPool turns(5, true), first(5, false); std::vector<size_t> seen;
    for (int i = 0; i < 10; i++) { auto s = turns.try_acquire(); assert(s && *s == size_t(i % 5)); turns.m_freeSlots[*s] = true;
        auto f = first.try_acquire(); assert(*f == 0); first.m_freeSlots[0] = true; }
    turns.m_freeSlots.assign(5, false); assert(!turns.try_acquire()); turns.m_freeSlots[3] = true; assert(*turns.try_acquire() == 3);
    puts("model ok");
}
"""
with tempfile.TemporaryDirectory() as t:
    src = Path(t) / "m.cpp"; src.write_text(model, encoding="utf8"); exe = Path(t) / "m.exe"
    r = subprocess.run(["g++", "-std=c++20", "-O2", "-Wall", str(src), "-o", str(exe)], capture_output=True, text=True); assert r.returncode == 0, r.stderr[:3000]
    r = subprocess.run([str(exe)], capture_output=True, text=True); assert r.returncode == 0, r.stdout + r.stderr; print(r.stdout.strip())
print("PASS stage172")
