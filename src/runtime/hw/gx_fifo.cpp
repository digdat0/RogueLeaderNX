// RL-NX (Stage136): optional hardware experiments.
#ifdef __SWITCH__
#include "../../../switch/deko/stage136.h"
#include "../../../extern/aurora/lib/gx/tile_packet.hpp" // RL-NX (Stage173)
#include "grid_run.h"
extern "C" bool rlnxGridRun(const uint8_t*, rlnx::grid::Run);
extern "C" bool rlnxTileRun(const uint8_t* packet); // RL-NX (Stage173)
#endif
#include "../../../extern/aurora/lib/gx/decoded_stream.hpp" // RL-NX: Stage 67.
extern "C" int rlnxGxTranslatorActive(); // RL-NX: Stage71 retains producer snapshot lengths.
extern "C" int rlnxGxDecodedOn(); // RL-NX: Stage 67 independent control.
extern "C" uint64_t rlnxBridgeAppendRaw32(const uint8_t* p); // RL-NX (Stage109): direct 32B raw FIFO append.
extern "C" uint64_t rlnxBridgeAppendRaw(const uint8_t* p, uint32_t n);
// RL-NX (Stage123): Inline raw-ring fast window eliminates cross-TU call on 99.95% of 32B/bulk bursts.
struct RlnxRawRingFast {
    uint8_t* cur;
    uint8_t* limit;
    uint32_t* headPtr;
    uint32_t len;
    uint64_t wrLocal;
};
extern "C" RlnxRawRingFast g_rlnxRawFast; // RL-NX (Stage109): direct bulk raw FIFO append.
// GX FIFOs: write-gather pipe -> PI FIFO in memory -> command processor.
//
// As on the console, everything the CPU writes to the gather pipe (0xCC008000) lands in the
// CPU FIFO in main memory at the PI write pointer. The command processor reads its own FIFO
// (CP base/end/read/write pointers) when reading is enabled; while the two are linked (CP_CR
// GP link, the normal immediate mode) its write pointer follows the PI's. Display lists are
// recorded by pointing the PI FIFO at a buffer with the link off, and executed later through
// CALL_DL. The GPU is infinitely fast here: commands run as soon as they are complete.
#include "gx_fifo.h"
#include "../../../extern/aurora/lib/gx/compiled_mesh.hpp" // RL-NX: Stage75 high-level mesh cache.
#ifdef __SWITCH__
#include "../gfx/bridge_timing.h"  // RL-NX: count display-list work on the bridge worker.
#endif

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <algorithm>
#include <atomic>  // RL-NX (9.57): the GP thread's posted PE events
#if defined(__aarch64__) || defined(RL_NX_PC_NEON)
#include <arm_neon.h> // RL-NX (Stage124): fused NEON 32B-block FIFO copy eliminates libc memmove on Core 1.
#endif
#include <string>
#include <unordered_map>
#include <vector>

#include "../runtime.h"
#include "../perfmon.h"  // RL-NX (Stage172): rlPmTick

namespace rt {
namespace {
u8 s_gpBuf[64];  // RL-NX (9.53): the gather buffer (s_gp below names it)
}  // namespace
// RL-NX (9.53): ctx.h's inline gather pipe (gpPut) - next free byte, and the burst limit (null: slow path).
u8* g_gpCur RT_HIDDEN = s_gpBuf;
u8* g_gpLimit RT_HIDDEN = s_gpBuf + 32;
// RL-NX (Stage 4): the limit ctx.h's wr8P/wr16P/wr32P and psqStoreQv's pipe case test: g_gpLimit while the - menu's
// FAST PIPE row is on (R2_FAST_PIPE, default on), null when it is off, so those writes go back to wrSlow's pipe case.
u8* g_gpLimitP RT_HIDDEN = s_gpBuf + 32;
bool s_fastPipe = true;
namespace {

GxStats s_stats;
GxSink s_sink = nullptr;
void (*s_syncHook)() = nullptr;  // the renderer catches up (the CPU looks at the GP's progress)
bool s_log = false;

// --- PI (CPU side) FIFO ---
u32 s_piBase = 0, s_piEnd = 0, s_piWp = 0;  // physical; wp bit 29 = wrap flag
// --- CP (GPU side) FIFO ---
u16 s_cpReg[0x40] = {};  // raw 16-bit registers 0x00..0x7E
u32 s_cpBase = 0, s_cpEnd = 0, s_cpWp = 0, s_cpRp = 0, s_cpHi = 0, s_cpLo = 0, s_cpBp = 0;
u16 s_cpCr = 0;
std::vector<u8> s_cmd;  // bytes of an incomplete command read from the CP FIFO

// RL-NX (9.57): the vertex formats command lengths depend on, as a struct: with the GP thread on, the game thread
// walks the stream with its own copy (s_vtxWalk) while the worker runs it with this one.
struct VtxState {
    u32 vcdLo = 0, vcdHi = 0;
    u32 vatA[8] = {}, vatB[8] = {}, vatC[8] = {};
    // RL-NX (Stage 5): vertexSize per format, cached (bit f of vsOk set = vs[f] is current). cpVtxWrite and the
    // save state load clear vsOk; struct copies carry a cache that matches the registers they copy.
    mutable u32 vs[8] = {};
    mutable u8 vsOk = 0;
};
VtxState s_vtx;

u32 compSize(u32 fmt) {
    switch (fmt) {
    case 0: case 1: return 1;
    case 2: case 3: return 2;
    case 4: return 4;
    default: return 0;
    }
}
u32 colSize(u32 fmt) {
    switch (fmt) {
    case 0: case 3: return 2;
    case 1: case 4: return 3;
    case 2: case 5: return 4;
    default: return 0;
    }
}
u32 idxSize(u32 type) { return type == 2 ? 1 : type == 3 ? 2 : 0; }

u32 vertexSize(u32 fmt, const VtxState& v) {  // RL-NX (9.57): of the given state
    const u32 lo = v.vcdLo, hi = v.vcdHi, A = v.vatA[fmt], B = v.vatB[fmt], C = v.vatC[fmt];
    u32 size = 0;
    for (int i = 0; i < 9; i++)
        if (lo & (1u << i)) size += 1;  // PNMTXIDX, TEX0..7MTXIDX
    const u32 pos = (lo >> 9) & 3;
    if (pos == 1) size += compSize((A >> 1) & 7) * ((A & 1) ? 3 : 2);
    else size += idxSize(pos);
    const u32 nrm = (lo >> 11) & 3;
    const bool nbt = (A >> 9) & 1;
    if (nrm == 1) size += compSize((A >> 10) & 7) * (nbt ? 9 : 3);
    else if (nrm) size += idxSize(nrm) * ((nbt && (A >> 31)) ? 3 : 1);
    const u32 c0 = (lo >> 13) & 3, c1 = (lo >> 15) & 3;
    if (c0 == 1) size += colSize((A >> 14) & 7);
    else size += idxSize(c0);
    if (c1 == 1) size += colSize((A >> 18) & 7);
    else size += idxSize(c1);
    struct Tex {
        u32 cnt, fmt;
    } tex[8] = {
        {(A >> 21) & 1, (A >> 22) & 7}, {B & 1, (B >> 1) & 7},         {(B >> 9) & 1, (B >> 10) & 7},
        {(B >> 18) & 1, (B >> 19) & 7}, {(B >> 27) & 1, (B >> 28) & 7}, {(C >> 5) & 1, (C >> 6) & 7},
        {(C >> 14) & 1, (C >> 15) & 7}, {(C >> 23) & 1, (C >> 24) & 7},
    };
    for (int i = 0; i < 8; i++) {
        const u32 t = (hi >> (2 * i)) & 3;
        if (t == 1) size += compSize(tex[i].fmt) * (tex[i].cnt ? 2 : 1);
        else size += idxSize(t);
    }
    return size;
}

inline u32 be32(const u8* p) { return (u32(p[0]) << 24) | (u32(p[1]) << 16) | (u32(p[2]) << 8) | p[3]; }
inline u32 be16(const u8* p) { return (u32(p[0]) << 8) | p[1]; }

// Length of the command at p, or 0 if more bytes are needed. RL-NX (9.57): `v` is the vertex state to size draws
// with (s_vtx unless the GP thread's walker asks).
size_t cmdLength(const u8* p, size_t avail, const VtxState& v = s_vtx) {
    const u8 op = p[0];
    if (op >= 0x80 && op < 0xC0) {
        if (avail < 3) return 0;
        // RL-NX (Stage 5): cmdLength was 2.35% of the CPU profile (every draw recomputed the size from VCD/VAT)
        const u32 f = op & 7;
        if (!(v.vsOk & (1u << f))) {
            v.vs[f] = vertexSize(f, v);
            v.vsOk |= u8(1u << f);
        }
        const u32 vs = v.vs[f];
        if (!vs && be16(p + 1)) {
            static int warned = 0;
            if (warned++ < 8)
                logf("gx", "draw %02X with %u vertices of size 0: VCD %08X/%08X VAT %08X %08X %08X", op, be16(p + 1), v.vcdLo,
                     v.vcdHi, v.vatA[op & 7], v.vatB[op & 7], v.vatC[op & 7]);
        }
        return 3 + size_t(be16(p + 1)) * vs;
    }
    switch (op) {
    case 0x00: case 0x48: return 1;
    case 0x08: return 6;
    case 0x10:
        if (avail < 5) return 0;
        return 5 + 4 * size_t((be32(p + 1) >> 16) + 1);
    case 0x20: case 0x28: case 0x30: case 0x38: return 5;
    case 0x40: return 9;
    case 0x61: return 5;
    case rlnx::tiles::kOpcode: return avail < 4 ? 0 : rlnx::tiles::bytes(p); // RL-NX (Stage173)
    default: return 1;  // unknown: skip a byte and resynchronize
    }
}

// RL-NX (Stage100): inline fast command-length helper for Core 1 walkBufDecoded/walkDlDecoded.
inline size_t cmdLengthFast(const u8* p, size_t avail, const VtxState& v) {
    const u8 op = p[0];
    if (op == 0x61) return 5;
    if (op == 0x08) return 6;
    if (op >= 0x80 && op < 0xC0) {
        if (avail < 3) return 0;
        const u32 f = op & 7;
        if (v.vsOk & (1u << f)) [[likely]] {
            const u32 vs = v.vs[f];
            if (vs) [[likely]] return 3 + size_t(be16(p + 1)) * vs;
        }
        return cmdLength(p, avail, v);
    }
    if (op == 0x10) {
        if (avail < 5) return 0;
        return 5 + 4 * size_t((be32(p + 1) >> 16) + 1);
    }
    if (op == 0x00 || op == 0x48) return 1;
    if (op == 0x40) return 9;
    if (op == 0x20 || op == 0x28 || op == 0x30 || op == 0x38) return 5;
    return cmdLength(p, avail, v); // RL-NX (Stage173): tile packets; 1 for an unknown opcode as before
}

void runDisplayList(u32 addr, u32 size, int depth);

// RL-NX (9.57/Stage131): a CP register write (opcode 0x08) as it affects command lengths.
// Only VCD (0x50/0x60) and VAT (0x70..0x97) affect vertex sizes; array base/stride (0xA0..0xBF) and
// matrix index (0x30) do not, so avoid invalidating s.vsOk on them.
// RL-NX (Stage190): an equal value leaves the computed sizes standing; the game repeats its formats for nearly every object.
void cpVtxWrite(VtxState& s, u8 reg, u32 v) {
    const auto put = [&s, v](u32& at, u8 keep) { if (at != v) { at = v; s.vsOk &= keep; } };
    if (reg == 0x50) put(s.vcdLo, 0);
    else if (reg == 0x60) put(s.vcdHi, 0);
    else if ((reg & 0xF8) == 0x70) put(s.vatA[reg & 7], u8(~(1u << (reg & 7))));
    else if ((reg & 0xF8) == 0x80) put(s.vatB[reg & 7], u8(~(1u << (reg & 7))));
    else if ((reg & 0xF8) == 0x90) put(s.vatC[reg & 7], u8(~(1u << (reg & 7))));
}

struct Recent {  // last commands, for desync reports
    u32 len = 0;
    bool dl = false;
    u8 bytes[12] = {};
};
Recent s_recent[64]; // RL-NX (Stage99B): power-of-2 ring eliminates % 48 division per command.
u32 s_recentPos = 0;

int s_cmdLog = 0;     // R2_FIFO_LOG=2: every command (first 16 bytes) once the GP FIFO has moved
int s_gpFifoSets = 0;  // GP FIFO base writes (GXSetGPFifo)

// RL-NX (9.57): the GP thread (gx_fifo.h). s_gpAsync is switched by the game thread with the worker drained, so
// whichever thread parses owns s_cmd and the VCD/VAT state at the time. s_gpParsing is set while gxGpParse runs
// (on the worker): the PE events execute() finds are then posted instead of applied.
bool s_gpAsync = false;
bool s_gpParsing = false;
// RL-NX (Stage 6): raw mode of the GP thread. The game thread's walker (walkBuf/cmdLength/walkDl, ~3-5 ms a frame
// in the 13:54 explosion profile at stock clocks) is skipped: the CP bytes go to the worker as they are and its
// parseChunk splits them with s_cmd/s_vtx, running called display lists from guest memory (runDisplayList). The walker
// copied each list at once because the game may rewrite it as soon as the read pointer has passed the call; here
// every CP register read waits for the worker first (s_gpDrainBridge), so the game can never see the read pointer
// past a list the worker has not run. PE events were already ordered (the worker posts them). Switched only with
// the worker drained (gxGpSetRaw); R2_GP_RAW=0 or the - menu's GP RAW row goes back to the walker.
bool s_gpRaw = true;
void (*s_gpDrainBridge)() = nullptr;  // the bridge worker has run everything queued (not the renderer)
// RL-NX (Stage 11): CP LAG (- menu row, R2_CP_LAG, default on). Raw mode drained the whole bridge backlog at every CP
// register read so the game never saw the read pointer past a display list the worker had not run - +3 ms of gxsync
// a frame on hardware (1532 vs 1537), which ate the walker's 2.5-4 ms and made GP RAW neutral. With CP LAG the
// reads do not wait: they report the read pointer the worker has really reached, as a real GP that lags behind
// does. cpRun records, for each chunk it hands over, the ring position after it (s_gpWritePos) and the read pointer
// after it; a CP read pops the chunks the worker has consumed (s_gpReadPos) and reports the last one's pointer
// (s_cpRpVis) - all of them consumed: the true one. A list is run with its chunk, so the game still sees the pointer
// past a call only once the worker has run the list. The internal pointer (watermark interrupts, breakpoint) moves
// at once as before. Off: the drain.
bool s_cpLag = true;
u64 (*s_gpWritePos)() = nullptr;  // bridge: ring position after everything queued so far
u64 (*s_gpReadPos)() = nullptr;   // bridge: ring position the worker has consumed
struct LagEntry {
    u64 pos;
    u32 rp;
};
constexpr u32 kLagCap = 512;
LagEntry s_lag[kLagCap];
u32 s_lagHead = 0, s_lagCount = 0;  // a ring of pending chunks, oldest at s_lagHead
u32 s_cpRpVis = 0;                  // the read pointer the game sees while chunks are pending
// RL-NX (Stage160/161): Exact 16-entry ring of in-flight zero-copy MEM1 spans [start, end).
// Eliminates Stage 160 false-positive dr_cpread drains (0.317-0.701 ms/f on Hoth) when rpVis == s_cpRp.
struct Mem1Span161 { u64 pos; u32 start; u32 end; };
constexpr u32 kMem1SpanCap = 64;        // RL-NX (Stage172): was 32; a chunk is now several pieces
constexpr u32 kMem1PieceBytes = 32768;  // RL-NX (Stage172): a wait lasts for the overlapped pieces, not the whole backlog
Mem1Span161 s_mem1Spans[kMem1SpanCap];
u32 s_mem1SpanHead = 0, s_mem1SpanCount = 0;
bool cpLagActive() { return s_cpLag && s_gpAsync && s_gpRaw && s_gpWritePos && s_gpReadPos; }
void cpLagClear() {
    s_lagHead = s_lagCount = 0;
    s_cpRpVis = s_cpRp;
    s_mem1SpanHead = s_mem1SpanCount = 0; // RL-NX (Stage161)
}
// the chunk just handed over ends at the current write position, with the read pointer at rp
inline void cpLagPushPos(u32 rp, u64 pos) {
    constexpr u32 kLagMask = kLagCap - 1;
    if (s_lagCount && s_lag[(s_lagHead + s_lagCount - 1) & kLagMask].pos == pos) [[likely]] {
        s_lag[(s_lagHead + s_lagCount - 1) & kLagMask].rp = rp;
        return;
    }
    if (s_lagCount == kLagCap) [[unlikely]] {
        s_lag[(s_lagHead + s_lagCount - 1) & kLagMask] = {pos, rp};
        return;
    }
    s_lag[(s_lagHead + s_lagCount) & kLagMask] = {pos, rp};
    s_lagCount++;
}
void cpLagPush(u32 rp) { cpLagPushPos(rp, s_gpWritePos()); }
// the read pointer the game may see now
inline void mem1SpanPrune(u64 done) noexcept {
    while (s_mem1SpanCount && s_mem1Spans[s_mem1SpanHead].pos <= done) {
        s_mem1SpanHead = (s_mem1SpanHead + 1u) & (kMem1SpanCap - 1u);
        s_mem1SpanCount--;
    }
}
u32 cpLagRp() {
    const u64 done = s_gpReadPos();
    while (s_lagCount && s_lag[s_lagHead].pos <= done) {
        s_cpRpVis = s_lag[s_lagHead].rp;
        s_lagHead = (s_lagHead + 1) % kLagCap;
        s_lagCount--;
    }
    if (!s_lagCount) s_cpRpVis = s_cpRp;
    if (s_mem1SpanCount) mem1SpanPrune(done); // RL-NX (Stage161)
    return s_cpRpVis;
}
// RL-NX (Stage160/161): Zero-copy MEM1 span push + exact interval overlap guard before writing [wp, wp+len) in MEM1.
extern "C" u64 rlnxBridgeAppendMem1Span(u32 offset, u32 len);
// RL-NX (Stage172): waits by reason, for [pm-172]: 0 full list, 1 GP read off, 2 write over a piece, 3 base/end/rp write.
void (*s_gpWaitPos)(u64) = nullptr;
u64 s_wait172[4][2]{};  // calls that had to wait, ticks
struct Wait172 {
    int why; u64 t0;
    explicit Wait172(int w) : why(w), t0(rlPmTick()) {}
    ~Wait172() { s_wait172[why][0]++; s_wait172[why][1] += rlPmTick() - t0; }
};
// The worker has read everything up to `pos` (a piece's position); later pieces stay in the list.
inline void mem1WaitPos(u64 pos, int why) noexcept {
    Wait172 w(why);
    if (s_gpWaitPos) s_gpWaitPos(pos);
    else if (s_gpDrainBridge) s_gpDrainBridge();
    if (s_gpReadPos) mem1SpanPrune(s_gpReadPos());
}
inline void mem1SpanPush(u64 pos, u32 start, u32 end) noexcept {
    if (s_mem1SpanCount == kMem1SpanCap) {
        if (s_gpReadPos) mem1SpanPrune(s_gpReadPos());
        if (s_mem1SpanCount == kMem1SpanCap) mem1WaitPos(s_mem1Spans[s_mem1SpanHead].pos, 0); // RL-NX (Stage172): the oldest
    }
    s_mem1Spans[(s_mem1SpanHead + s_mem1SpanCount) & (kMem1SpanCap - 1u)] = {pos, start, end};
    s_mem1SpanCount++;
}
inline void mem1SpanDrain() noexcept { // RL-NX (Stage161b): drain in-flight MEM1 spans before FIFO teardown/reset.
    if (!s_mem1SpanCount) [[likely]] return;
    if (s_gpReadPos) mem1SpanPrune(s_gpReadPos());
    if (!s_mem1SpanCount) [[likely]] return;
    Wait172 w(1); // RL-NX (Stage172)
    if (s_gpDrainBridge) s_gpDrainBridge();
    s_mem1SpanHead = s_mem1SpanCount = 0;
}
inline void mem1SpanGuard(u32 wp, u32 len) noexcept {
    if (!s_mem1SpanCount) [[likely]] return;
    if (s_gpReadPos) mem1SpanPrune(s_gpReadPos());
    if (!s_mem1SpanCount) [[likely]] return;
    const u32 wEnd = wp + len;
    // RL-NX (Stage172): wait for the newest overlapped piece only (pieces are read in order), as a real CPU waits for
    // the GP to pass the bytes it is about to overwrite. This used to wait for the whole backlog, 7.5 ms a time.
    for (u32 i = s_mem1SpanCount; i-- > 0;) {
        const auto& sp = s_mem1Spans[(s_mem1SpanHead + i) & (kMem1SpanCap - 1u)];
        if (wp < sp.end && wEnd > sp.start) [[unlikely]] {
            mem1WaitPos(sp.pos, 2);
            return;
        }
    }
}
GxChunkSink s_chunkSink = nullptr;
GxDecodedSink s_decodedSink = nullptr; // RL-NX: Stage 67 producer-sized snapshots.
GxChunkSink s_dlSink = nullptr;  // a called display list's bytes, copied when the game thread walks the call
rlnx::gxmesh::Cache s_meshCache; // RL-NX: Stage75 producer-owned admission and mutation checks.
void(*s_meshQueue)(rlnx::gxmesh::Mesh*)=nullptr;
bool(*s_meshExecute)(rlnx::gxmesh::Mesh*)=nullptr;
bool(*s_meshCanAccept)(u8)=nullptr; // RL-NX (Stage104): cheap precondition check before cache admission.
VtxState s_vtxWalk;              // game thread: the walker's vertex state
std::vector<u8> s_walkCmd;       // game thread: a command cut by the end of a chunk (the walker's s_cmd)
size_t s_walkHead = 0;           // RL-NX (Stage100): read cursor in s_walkCmd to avoid per-burst erase memmove.
// RL-NX (Stage101): Fixed raw byte buffer avoids std::vector::resize() zero-initialization (0.51 ms/frame on Core 1).
constexpr size_t kDecPayCap = 32768;
u8 s_decPayBuf[kDecPayCap];
size_t s_decPayLen = 0;
std::vector<u32> s_decLens(1, 0u);
inline void walkCmdCompact() {
    if (s_walkHead) {
        if (s_walkHead >= s_walkCmd.size()) s_walkCmd.clear();
        else s_walkCmd.erase(s_walkCmd.begin(), s_walkCmd.begin() + ptrdiff_t(s_walkHead));
        s_walkHead = 0;
    }
}
inline void flushDecodedLocal() {
    if (s_decLens.size() <= 1) return;
    s_decLens[0] = u32(s_decLens.size() - 1);
    if (s_decodedSink) s_decodedSink(s_decPayBuf, u32(s_decPayLen), s_decLens.data(), u32(s_decLens.size() * 4));
    s_decPayLen = 0;
    s_decLens.resize(1);
}
// RL-NX (Stage102B/109/123): Inline 32B/bulk raw-ring fast path skips cross-TU rlnxBridgeAppendRaw32 on 99.95% of bursts.
inline void flushRawLocal() {}
// RL-NX (Stage124): Inline NEON 32B-strided copy & dual-copy eliminate libc memmove calls on Core 1 GX FIFO writes.
__attribute__((always_inline)) static inline void copy32xN(u8* __restrict dst, const u8* __restrict src, u32 n) noexcept {
#if defined(__aarch64__) || defined(RL_NX_PC_NEON)
    for (u32 i = 0; i < n; i += 32u) {
        const uint8x16_t a = vld1q_u8(src + i);
        const uint8x16_t b = vld1q_u8(src + i + 16u);
        vst1q_u8(dst + i, a);
        vst1q_u8(dst + i + 16u, b);
    }
#else
    memcpy(dst, src, n);
#endif
}
// RL-NX (Stage124/128/130): Inline NEON 32B-strided dual-copy. dst1 is always the cold MEM1 FIFO shadow ring
// (g_ram + wp), so use ARM64 non-temporal stnp to keep MEM1 100% intact without polluting Cortex-A57 L1D/L2.
// Targeted memory output operand avoids a full compiler memory barrier on every 32B iteration.
__attribute__((always_inline)) static inline void copy32xN_dual(u8* __restrict dst1, u8* __restrict dst2,
                                                                const u8* __restrict src, u32 n) noexcept {
#if defined(__aarch64__) || defined(RL_NX_PC_NEON)
    for (u32 i = 0; i < n; i += 32u) {
        const uint8x16_t a = vld1q_u8(src + i);
        const uint8x16_t b = vld1q_u8(src + i + 16u);
#if defined(__aarch64__)
        struct Chunk32 { u8 b[32]; };
        __asm__ volatile("stnp %q1, %q2, [%3]"
                         : "=m"(*reinterpret_cast<Chunk32*>(dst1 + i))
                         : "w"(a), "w"(b), "r"(dst1 + i));
#else // RL-NX (Stage173): PC recording build
        vst1q_u8(dst1 + i, a);
        vst1q_u8(dst1 + i + 16u, b);
#endif
        vst1q_u8(dst2 + i, a);
        vst1q_u8(dst2 + i + 16u, b);
    }
#else
    memcpy(dst1, src, n);
    memcpy(dst2, src, n);
#endif
}
// RL-NX (Stage130): Overlapping 1..32B copy avoids 5-branch bit-decomposition ladder on every small GX packet.
__attribute__((always_inline)) static inline void copySmall32(u8* __restrict dst, const u8* __restrict src, u32 n) noexcept {
    if (n >= 16u) {
        __builtin_memcpy(dst, src, 16);
        __builtin_memcpy(dst + n - 16u, src + n - 16u, 16);
    } else if (n >= 8u) {
        __builtin_memcpy(dst, src, 8);
        __builtin_memcpy(dst + n - 8u, src + n - 8u, 8);
    } else if (n >= 4u) {
        __builtin_memcpy(dst, src, 4);
        __builtin_memcpy(dst + n - 4u, src + n - 4u, 4);
    } else if (n >= 2u) {
        __builtin_memcpy(dst, src, 2);
        dst[n - 1u] = src[n - 1u];
    } else if (n) {
        *dst = *src;
    }
}
__attribute__((always_inline)) inline void pushRawLocal32(const u8* p, u32 rpAfter) {
    if (s_chunkSink) [[likely]] {
        u8* cur = g_rlnxRawFast.cur;
        u64 pos;
        if (cur && cur + 32u <= g_rlnxRawFast.limit) [[likely]] {
            copy32xN(cur, p, 32u);
            g_rlnxRawFast.cur = cur + 32u;
            const u32 newLen = g_rlnxRawFast.len + 32u;
            g_rlnxRawFast.len = newLen;
            pos = g_rlnxRawFast.wrLocal + 32u;
            g_rlnxRawFast.wrLocal = pos;
            *g_rlnxRawFast.headPtr = newLen | 0x40000000u;
        } else {
            pos = rlnxBridgeAppendRaw32(p);
        }
        if (cpLagActive()) cpLagPushPos(rpAfter, pos);
    }
}
inline void pushRawLocal(const u8* p, size_t n, u32 rpAfter) {
    if (s_chunkSink) [[likely]] {
        u8* cur = g_rlnxRawFast.cur;
        u64 pos;
        if (cur && (n & 3u) == 0 && cur + n <= g_rlnxRawFast.limit) [[likely]] {
            if ((n & 31u) == 0) copy32xN(cur, p, u32(n));
            else memcpy(cur, p, n);
            g_rlnxRawFast.cur = cur + n;
            const u32 newLen = g_rlnxRawFast.len + u32(n);
            g_rlnxRawFast.len = newLen;
            pos = g_rlnxRawFast.wrLocal + n;
            g_rlnxRawFast.wrLocal = pos;
            *g_rlnxRawFast.headPtr = newLen | 0x40000000u;
        } else {
            pos = rlnxBridgeAppendRaw(p, u32(n));
        }
        if (cpLagActive()) cpLagPushPos(rpAfter, pos);
    }
}
void (*s_gpKickHook)() = nullptr;
void (*s_gpDrainAll)() = nullptr;
void (*s_gpFence)() = nullptr;
// Posted by the worker: the latest token value and how many tokens (without / with interrupt) and draw dones
// it has run. The game thread applies what changed since it last looked (gxGpPoll).
std::atomic<u32> s_gpTokVal{0}, s_gpTokSeq{0}, s_gpTokIrqSeq{0}, s_gpFinSeq{0};
u32 s_gpTokSeen = 0, s_gpTokIrqSeen = 0, s_gpFinSeen = 0;  // game thread

void gpToken(u16 token, bool irq) {
    if (!s_gpParsing) return peToken(token, irq);
    if (s_gpFence) s_gpFence();  // the game may reuse what earlier draws read once it sees the token
    s_gpTokVal.store(token, std::memory_order_relaxed);
    (irq ? s_gpTokIrqSeq : s_gpTokSeq).fetch_add(1, std::memory_order_release);
    wakeGuest();
}
void gpFinish() {
    if (!s_gpParsing) return peFinish();
    if (s_gpFence) s_gpFence();
    s_gpFinSeq.fetch_add(1, std::memory_order_release);
    wakeGuest();
}

void execute(const u8* p, size_t len, int depth) {
    const u8 op = p[0];
    bool known = true;
    if (s_cmdLog >= 2 && s_gpFifoSets >= 2 && op != 0x00) [[unlikely]] {
        char hexb[64] = {};
        for (size_t k = 0; k < len && k < 16; k++) snprintf(hexb + 3 * k, 4, "%02X ", p[k]);
        logf("cmd", "%s%s(len %zu)", depth ? "DL " : "", hexb, len);
    }
    if (op >= 0x80 && op < 0xC0) {
        s_stats.draws++;
        s_stats.vertices += be16(p + 1);
    } else {
        switch (op) {
        case 0x00: case 0x48: break;
        case 0x08: {
            s_stats.cp++;
            const u8 reg = p[1];
            const u32 v = be32(p + 2);
            cpVtxWrite(s_vtx, reg, v);  // RL-NX (9.57)
            break;
        }
        case 0x10: s_stats.xf++; break;
        case 0x20: case 0x28: case 0x30: case 0x38: s_stats.xf++; break;
        case 0x40: {
            s_stats.dl++;
            const u32 a = be32(p + 1), n = be32(p + 5);
            if (s_cmdLog >= 2 && s_gpFifoSets >= 2) logf("gx", "call display list %08X size %X", a, n);
            if (depth == 0) runDisplayList(a, n, depth + 1);
            break;
        }
        case 0x61: {
            s_stats.bp++;
            const u32 v = be32(p + 1);
            const u8 reg = u8(v >> 24);
            if (s_log && (reg == 0x45 || reg == 0x47 || reg == 0x48 || reg == 0x52))
                logf("gx", "BP %02X = %06X%s", reg, v & 0xFFFFFF, depth ? " (display list)" : "");
            // RL-NX (9.57): posted to the game thread when the GP thread runs this (gpToken / gpFinish)
            if (reg == 0x45 && (v & 2)) gpFinish();
            else if (reg == 0x47) gpToken(u16(v), true);
            else if (reg == 0x48) gpToken(u16(v), false);
            break;
        }
        default:
            known = false;
            if (s_stats.unknown++ < 16) {
                logf("gx", "unknown FIFO opcode %02X (%s); last commands, oldest first:", op, depth ? "display list" : "FIFO");
                for (u32 i = 0; i < 64; i++) {
                    const Recent& r = s_recent[(s_recentPos + i) & 63];
                    if (!r.len) continue;
                    char hexb[64] = {};
                    for (u32 k = 0; k < r.len && k < 12; k++) snprintf(hexb + 3 * k, 4, "%02X ", r.bytes[k]);
                    logf("gx", "  %s len %5u: %s", r.dl ? "DL  " : "FIFO", r.len, hexb);
                }
            }
            break;
        }
    }
    {
        // RL-NX (Stage99B): power-of-2 mask + inline copy avoids % 48 and out-of-line memcpy on ~35k cmds/frame.
        Recent& r = s_recent[s_recentPos++ & 63];
        r.len = u32(len);
        r.dl = depth != 0;
        // RL-NX (Stage101): fast word copy for s_recent (4B/8B/12B) instead of byte loop.
        if (len >= 12) { memcpy(r.bytes, p, 12); }
        else if (len >= 5) { memcpy(r.bytes, p, 5); for (size_t k = 5; k < len; ++k) r.bytes[k] = p[k]; }
        else { for (size_t k = 0; k < len; ++k) r.bytes[k] = p[k]; }
    }
    // The renderer gets every command, display list contents inline (not the CALL_DL).
    if (s_sink && op != 0x40 && known) s_sink(p, u32(len));
}

// RL-NX (Stage132): Direct worker-only sink entry point (gx_bridge.cpp) bypasses indirect s_sink + bridgeSink TLS check.
extern "C" void rlnxOnCommandFast(const u8* cmd, u32 len);

// RL-NX (Stage190): gx_bridge.cpp: this register write changes nothing on either side; it needs no further handling.
extern "C" bool rlnxRepeatBp(const u8* cmd);
extern "C" bool rlnxRepeatCp(const u8* cmd);
extern "C" bool rlnxRepeatXf(const u8* cmd);
static inline void callSinkFast(const u8* p, u32 len) {
    if (s_gpAsync) [[likely]] rlnxOnCommandFast(p, len);
    else s_sink(p, len);
}

// Commands in a display list run with the current CP state.
void runDisplayList(u32 addr, u32 size, int depth) {
#ifdef __SWITCH__
    gfx::BridgeWorkScope timing(gfx::BridgeWork::DisplayList);  // RL-NX: raw CP list on the bridge worker.
#endif
    const u8* base = physPtr(addr, size);
    if (!base) {
        logf("gx", "display list outside memory: %08X size %X", addr, size);
        return;
    }
    size_t pos = 0;
    size_t meshSkipUntil = 0; // RL-NX (Stage104): skip failed mesh run without O(K^2) suffix re-admission.
    // RL-NX (Stage131): Hoist loop-invariant flags out of the per-command display list loop.
    const bool meshEligible = s_gpRaw && s_meshExecute && rlnxGxMeshesOn() && rlnxGxTranslatorActive() &&
                              !g_oracleIo && !RT_WATCHING() && !g_trace && !s_log && !s_cmdLog;
    const bool fastSink = !s_cmdLog && !s_log && s_sink != nullptr;
    while (pos < size) {
        const u8 op = base[pos];
        if (op == 0x00) { pos++; continue; }
        // RL-NX (Stage102/104/131): GX MESHES acceleration on Core 2 in R2_GP_RAW=1 mode.
        if (op >= 0x80 && op < 0xA8 && meshEligible && pos >= meshSkipUntil &&
            (!s_meshCanAccept || s_meshCanAccept(op))) {
            rlnx::gxmesh::Key key{};
            key.address = addr + u32(pos);
            key.cp[0] = s_vtx.vcdLo;
            key.cp[1] = s_vtx.vcdHi;
            std::array<u32, 8> strides{};
            const u32 f = op & 7;
            key.cp[2 + f * 3] = s_vtx.vatA[f];
            key.cp[3 + f * 3] = s_vtx.vatB[f];
            key.cp[4 + f * 3] = s_vtx.vatC[f];
            if (!(s_vtx.vsOk & (1u << f))) {
                s_vtx.vs[f] = vertexSize(f, s_vtx);
                s_vtx.vsOk |= u8(1u << f);
            }
            strides[f] = s_vtx.vs[f];
            if (auto* mesh = s_meshCache.find_or_admit(key, {base + pos, size - pos}, strides)) {
                if (s_meshExecute(mesh)) {
                    s_stats.draws += mesh->draws.size();
                    s_stats.vertices += mesh->vertexCount;
                    pos += mesh->original.size();
                    continue;
                }
                rlnx::gxmesh::counters[5].fetch_add(1, std::memory_order_relaxed);
                meshSkipUntil = pos + mesh->original.size();
            }
        }
        // RL-NX (Stage103/131/133): Single-dispatch display-list loop eliminates double cmdLengthFast + op dispatch.
        const size_t avail = size - pos;
        if (fastSink) [[likely]] {
            if (op >= 0x80 && op < 0xC0) {
                if (avail < 3) break;
                const u32 f = op & 7;
                size_t len;
                if (s_vtx.vsOk & (1u << f)) [[likely]] {
                    const u32 vs = s_vtx.vs[f];
                    len = vs ? (3 + size_t(be16(base + pos + 1)) * vs) : cmdLength(base + pos, avail, s_vtx);
                } else {
                    len = cmdLength(base + pos, avail, s_vtx);
                }
                if (!len || len > avail) break;
                s_stats.draws++;
                s_stats.vertices += be16(base + pos + 1);
                callSinkFast(base + pos, u32(len));
                pos += len;
                continue;
            }
            if (op == 0x61) {
                if (avail < 5) break;
                const u8 reg = base[pos + 1];
                if (reg != 0x45 && reg != 0x47 && reg != 0x48) [[likely]] {
                    s_stats.bp++;
                    if (!s_gpAsync || !rlnxRepeatBp(base + pos)) callSinkFast(base + pos, 5u); // RL-NX (Stage190)
                    pos += 5;
                    continue;
                }
                execute(base + pos, 5u, depth);
                pos += 5;
                continue;
            }
            if (op == 0x10) {
                if (avail < 5) break;
                const size_t len = 5 + 4 * size_t((be32(base + pos + 1) >> 16) + 1);
                if (len > avail) break;
                s_stats.xf++;
                if (len != 9 || !s_gpAsync || !rlnxRepeatXf(base + pos)) callSinkFast(base + pos, u32(len)); // RL-NX (Stage190)
                pos += len;
                continue;
            }
            if (op == 0x08) {
                if (avail < 6) break;
                s_stats.cp++;
                cpVtxWrite(s_vtx, base[pos + 1], be32(base + pos + 2));
                if (!s_gpAsync || !rlnxRepeatCp(base + pos)) callSinkFast(base + pos, 6u); // RL-NX (Stage190)
                pos += 6;
                continue;
            }
            if ((op & 0xE7) == 0x20) {
                if (avail < 5) break;
                s_stats.xf++;
                callSinkFast(base + pos, 5u);
                pos += 5;
                continue;
            }
            if (op == 0x48) {
                callSinkFast(base + pos, 1u);
                pos += 1;
                continue;
            }
        }
        const size_t len = cmdLengthFast(base + pos, avail, s_vtx);
        if (!len || len > avail) break;
        execute(base + pos, len, depth);
        pos += len;
    }
}

// CP_CR bits
constexpr u16 CR_READ = 1 << 0, CR_BP = 1 << 1, CR_OVFINT = 1 << 2, CR_UNFINT = 1 << 3, CR_LINK = 1 << 4,
              CR_BPINT = 1 << 5;
bool s_bpHit = false;  // CP_SR breakpoint: the GP stopped at the breakpoint

// Bytes written but not yet read by the GP (it only lags behind a breakpoint).
u32 cpDistance() {
    const u32 size = s_cpEnd + 32 - s_cpBase;
    if (!s_cpEnd || s_cpEnd <= s_cpBase) return 0;
    return s_cpWp >= s_cpRp ? s_cpWp - s_cpRp : s_cpWp + size - s_cpRp;
}
// The watermark flags are live, as the hardware evaluates them: the SDK suspends the writing
// thread on overflow and resumes it on underflow.
bool cpOverflow() { return cpDistance() > s_cpHi; }
bool cpUnderflow() { return cpDistance() < s_cpLo; }

void cpUpdateIrq() {
    const bool on = (s_bpHit && (s_cpCr & CR_BPINT)) || ((s_cpCr & CR_OVFINT) && cpOverflow()) ||
                    ((s_cpCr & CR_UNFINT) && cpUnderflow());
    piSetIrq(PI_CP, on);
}

// RL-NX (9.53): commands run straight from the FIFO in guest memory. Every 32-byte burst used to be
// appended to s_cmd, split there and erased from its front (a vector insert and a memmove per burst,
// ~0.7 ms a frame in the 20:14 profile); now only a command cut by the end of a chunk is carried over
// in s_cmd, and the chunks after it join it there until it completes. The read pointer moves before
// the commands run, as it did when they ran after cpRun's loop.
// RL-NX (9.57): moved out of cpRun so the GP thread (gxGpParse) runs the same splitter.
// RL-NX (Stage103): inline fast dispatch for Core 2 parseChunk (skips 0x00 burst-pad NOPs and s_recent copies).
#ifdef __SWITCH__
// RL-NX (Stage173): a tile packet goes to the bridge whole; when it cannot take it, the game's own commands do.
void execFast(const u8* p, size_t len);
void execTiles(const u8* p) {
    if (!s_cmdLog && !s_log && s_sink && !g_oracleIo && !g_trace && !RT_WATCHING() && rlnxTileRun(p)) {
        rlnx::tiles::Header h;
        memcpy(&h, p, sizeof h);
        const u8* t = p + rlnx::tiles::bytes(h.groups, 0);
        s_stats.xf++;
        s_stats.bp += h.groups;
        for (u32 i = 0; i < h.tiles; ++i) {
            const u32 kind = t[i * sizeof(rlnx::tiles::Tile) + 12];
            s_stats.draws += rlnx::tiles::side(kind);
            s_stats.vertices += rlnx::tiles::vertices(kind);
        }
        return;
    }
    rlnx::tiles::expand(p, [](const u8* c, u32 n) {
        for (u32 at = 0; at < n;) {
            const size_t len = cmdLengthFast(c + at, n - at, s_vtx);
            if (!len || at + len > n) { logf("gx", "tile packet: bad expansion"); return; }
            execFast(c + at, len);
            at += u32(len);
        }
    });
}
#endif
inline void execFast(const u8* p, size_t len) {
    const u8 op = p[0];
#ifdef __SWITCH__
    if (op == rlnx::tiles::kOpcode) [[unlikely]] return execTiles(p); // RL-NX (Stage173)
#endif
    if (!s_cmdLog && !s_log && s_sink) [[likely]] {
        if (op == 0x61) {
            const u8 reg = p[1];
            if (reg != 0x45 && reg != 0x47 && reg != 0x48) [[likely]] {
                s_stats.bp++;
                callSinkFast(p, 5u);
                return;
            }
        } else if (op == 0x10) {
            s_stats.xf++;
            callSinkFast(p, u32(len));
            return;
        } else if (op == 0x08) {
            s_stats.cp++;
            cpVtxWrite(s_vtx, p[1], be32(p + 2));
            callSinkFast(p, 6u);
            return;
        } else if (op >= 0x80 && op < 0xC0) {
            s_stats.draws++;
            s_stats.vertices += be16(p + 1);
            callSinkFast(p, u32(len));
            return;
        } else if ((op & 0xE7) == 0x20) {
            // RL-NX (Stage124): Fast-dispatch LOAD_INDX_A..D (5B) without execute()/s_recent overhead.
            s_stats.xf++;
            callSinkFast(p, 5u);
            return;
        } else if (op == 0x48) {
            // RL-NX (Stage124): Fast-dispatch INV_VTX (1B).
            callSinkFast(p, 1u);
            return;
        }
    }
    execute(p, len, 0);
}
void parseChunk(const u8* src, size_t n) {
    size_t pos = 0;
    const bool fastSink = !s_cmdLog && !s_log && s_sink != nullptr;
    // RL-NX (Stage135): Fix sticky s_cmd copy-and-erase when a command straddles a chunk boundary.
    // Complete ONLY the one straddling command from `src` into `s_cmd`, dispatch it, clear `s_cmd`,
    // and then fall through to the zero-copy single-switch `src` loop for the remainder of the chunk.
    if (!s_cmd.empty()) {
        size_t lead = 0;
        while (lead < s_cmd.size() && s_cmd[lead] == 0x00) lead++;
        if (lead) s_cmd.erase(s_cmd.begin(), s_cmd.begin() + ptrdiff_t(lead));
        if (!s_cmd.empty()) {
            size_t len = cmdLengthFast(s_cmd.data(), s_cmd.size(), s_vtx);
            if (!len) {
                const size_t hdrNeed = std::min<size_t>(n, 16u);
                s_cmd.insert(s_cmd.end(), src, src + hdrNeed);
                src += hdrNeed;
                n -= hdrNeed;
                len = cmdLengthFast(s_cmd.data(), s_cmd.size(), s_vtx);
            }
            if (!len || len > s_cmd.size() + n) {
                if (n) s_cmd.insert(s_cmd.end(), src, src + n);
                return;
            }
            if (len > s_cmd.size()) {
                const size_t take = len - s_cmd.size();
                s_cmd.insert(s_cmd.end(), src, src + take);
                src += take;
                n -= take;
            }
            if (s_cmd.size() == len) {
                execFast(s_cmd.data(), len);
                s_cmd.clear();
            } else {
                size_t sp = 0;
                while (sp < s_cmd.size()) {
                    if (s_cmd[sp] == 0x00) { sp++; continue; }
                    const size_t sl = cmdLengthFast(&s_cmd[sp], s_cmd.size() - sp, s_vtx);
                    if (!sl || sp + sl > s_cmd.size()) break;
                    execFast(&s_cmd[sp], sl);
                    sp += sl;
                }
                if (sp == s_cmd.size()) {
                    s_cmd.clear();
                } else {
                    if (sp) s_cmd.erase(s_cmd.begin(), s_cmd.begin() + ptrdiff_t(sp));
                    if (n) {
                        s_cmd.insert(s_cmd.end(), src, src + n);
                        size_t rp = 0;
                        while (rp < s_cmd.size()) {
                            if (s_cmd[rp] == 0x00) { rp++; continue; }
                            const size_t rl = cmdLengthFast(&s_cmd[rp], s_cmd.size() - rp, s_vtx);
                            if (!rl || rp + rl > s_cmd.size()) break;
                            execFast(&s_cmd[rp], rl);
                            rp += rl;
                        }
                        if (rp) s_cmd.erase(s_cmd.begin(), s_cmd.begin() + ptrdiff_t(rp));
                    }
                    return;
                }
            }
        }
    }
    if (!n) return;
    // RL-NX (Stage131): Single-switch decode + dispatch in parseChunk eliminates redundant op checks.
    if (fastSink) [[likely]] {
            while (pos < n) {
                const u8 op = src[pos];
                if (op == 0x00) { pos++; continue; }
                const size_t avail = n - pos;
                if (op == 0x61) {
                    if (avail < 5) break;
                    const u8 reg = src[pos + 1];
                    if (reg != 0x45 && reg != 0x47 && reg != 0x48) [[likely]] {
                        s_stats.bp++;
                        if (!s_gpAsync || !rlnxRepeatBp(src + pos)) callSinkFast(src + pos, 5u); // RL-NX (Stage190)
                    } else {
                        execute(src + pos, 5u, 0);
                    }
                    pos += 5;
                    continue;
                }
                if (op == 0x10) {
                    if (avail < 5) break;
                    const size_t len = 5 + 4 * size_t((be32(src + pos + 1) >> 16) + 1);
                    if (len > avail) break;
                    s_stats.xf++;
                    if (len != 9 || !s_gpAsync || !rlnxRepeatXf(src + pos)) callSinkFast(src + pos, u32(len)); // RL-NX (Stage190)
                    pos += len;
                    continue;
                }
                if (op == 0x08) {
                    if (avail < 6) break;
                    s_stats.cp++;
                    cpVtxWrite(s_vtx, src[pos + 1], be32(src + pos + 2));
                    if (!s_gpAsync || !rlnxRepeatCp(src + pos)) callSinkFast(src + pos, 6u); // RL-NX (Stage190)
                    pos += 6;
                    continue;
                }
                if (op >= 0x80 && op < 0xC0) {
                    if (avail < 3) break;
                    const u32 f = op & 7;
                    size_t len;
                    if (s_vtx.vsOk & (1u << f)) [[likely]] {
                        const u32 vs = s_vtx.vs[f];
                        len = vs ? (3 + size_t(be16(src + pos + 1)) * vs) : cmdLength(src + pos, avail, s_vtx);
                    } else {
                        len = cmdLength(src + pos, avail, s_vtx);
                    }
                    if (!len || len > avail) break;
#ifdef __SWITCH__
                    // RL-NX (Stage139): no hash, heap, mesh lookup or speculative replay.
                    // A state command, partial strip or ring boundary ends this run.
                    if (op==0x98 && s_gpParsing && s_gpRaw && s136::on(s136::Stage138) &&
                        !g_oracleIo && !g_trace && !RT_WATCHING()) {
                        const auto* row=src+pos;
                        if (s_vtx.vs[0]!=8) s136::note138(s136::StrideReject);
                        else if (!row[1] && rlnx::grid::shape(row[2])) {
                            const auto run=rlnx::grid::scan(row,avail);
                            if (run.rows<2) s136::note138(avail-len<3 || row[len]==0x98 ?
                                s136::SplitStrip : s136::SingleStrip);
                            // Stage140: a complete isolated row can use the same guarded
                            // bridge and ordered state job, including at a ring split.
                            if (run.rows) {
                                // RL-NX (Stage139): rejected runs also take one pass.
                                // Do not retry the same layout on every shorter suffix.
                                if (!rlnxGridRun(row,run)) {
                                    for (unsigned i=0;i<run.rows;++i) {
                                        const u32 bytes=3+8*row[2];
                                        callSinkFast(row,bytes);
                                        row+=bytes;
                                    }
                                }
                                s_stats.draws+=run.rows;
                                s_stats.vertices+=run.vertices;
                                pos+=run.bytes;
                                continue;
                            }
                        }
                    }
#endif
                    s_stats.draws++;
                    s_stats.vertices += be16(src + pos + 1);
                    callSinkFast(src + pos, u32(len));
                    pos += len;
                    continue;
                }
                if ((op & 0xE7) == 0x20) {
                    if (avail < 5) break;
                    s_stats.xf++;
                    callSinkFast(src + pos, 5u);
                    pos += 5;
                    continue;
                }
                if (op == 0x48) {
                    callSinkFast(src + pos, 1u);
                    pos += 1;
                    continue;
                }
                if (op == 0x40) {
                    // RL-NX (Stage133): Direct CALL_DL dispatch skips execute() & s_recent copy.
                    if (avail < 9) break;
                    s_stats.dl++;
                    runDisplayList(be32(src + pos + 1), be32(src + pos + 5), 1);
                    pos += 9;
                    continue;
                }
                const size_t len = cmdLengthFast(src + pos, avail, s_vtx);
                if (!len || len > avail) break;
#ifdef __SWITCH__
                if (op == rlnx::tiles::kOpcode) execTiles(src + pos); // RL-NX (Stage173)
                else
#endif
                execute(src + pos, len, 0);
                pos += len;
            }
        } else {
            while (pos < n) {
                if (src[pos] == 0x00) { pos++; continue; }
                const size_t len = cmdLengthFast(src + pos, n - pos, s_vtx);
                if (!len || pos + len > n) break;
                execFast(src + pos, len);
                pos += len;
            }
        }
        if (pos < n) s_cmd.assign(src + pos, src + n);
}

// RL-NX (9.57): the GP thread's walker, on the game thread. It finds where each command ends (which needs the
// vertex formats, so it follows the CP writes, those inside display lists included) and hands the worker whole
// commands only. A display-list call is replaced by a copy of the list taken now: the game may rewrite the list
// as soon as the GP's read pointer has passed the call, which it does here at once, long before the worker runs it
// (the first GP-thread build read the lists late and lost the stream: a rewritten list's vertex formats sized the
// draws after it wrongly, "unknown FIFO opcode E3" at 92 s in the Ryujinx attract).
// RL-NX: Stage 67 reuse the producer's sizes; the bridge never sizes these commands again.
// DL payloads are copied while walking, before the producer can rewrite their CP formats/data.
// RL-NX: Stage 67 metadata-only scratch. One payload copy, directly into the worker ring.
void decodedSpan(const u8* p,u32 bytes,std::vector<u32>& lengths,u32 flags) {
    if(lengths.size()>1 || (flags&rlnx::gxdecode::DlEntry)) {
        lengths[0]=u32(lengths.size()-1)|flags;
        s_decodedSink(p,bytes,lengths.data(),u32(lengths.size()*4));
    }
    lengths.resize(1);
}
void walkDlDecoded(u32 addr,u32 size) {
    const u8* base=physPtr(addr,size);
    if(!base){logf("gx","display list outside memory: %08X size %X",addr,size);return;}
    static std::vector<u32> lengths(1);
    size_t pos=0,start=0;u32 flags=rlnx::gxdecode::DlDepth|rlnx::gxdecode::DlEntry;
    while(pos<size) {
        // RL-NX: Stage75 replace a whole geometry run with one leased mesh job. CP state is unchanged
        // by admitted runs; material/register/copy/token commands still run in their original order.
        if(s_meshQueue&&rlnxGxMeshesOn()&&rlnxGxTranslatorActive()&&!g_oracleIo&&!RT_WATCHING()&&!g_trace&&!s_log&&!s_cmdLog&&base[pos]>=0x80&&base[pos]<0xa8){
            rlnx::gxmesh::Key key{};key.address=addr+u32(pos);key.cp[0]=s_vtxWalk.vcdLo;key.cp[1]=s_vtxWalk.vcdHi;
            // RL-NX: Runs stop at format changes. Reuse the existing size cache for this format only;
            // do not recompute eight vertex layouts on every mesh-cache lookup.
            std::array<u32,8> strides{};const u32 f=base[pos]&7;
            key.cp[2+f*3]=s_vtxWalk.vatA[f];key.cp[3+f*3]=s_vtxWalk.vatB[f];key.cp[4+f*3]=s_vtxWalk.vatC[f];
            if(!(s_vtxWalk.vsOk&(1u<<f))){s_vtxWalk.vs[f]=vertexSize(f,s_vtxWalk);s_vtxWalk.vsOk|=u8(1u<<f);}
            strides[f]=s_vtxWalk.vs[f];
            if(auto* mesh=s_meshCache.find_or_admit(key,{base+pos,size-pos},strides)){
                decodedSpan(base+start,u32(pos-start),lengths,flags);flags=rlnx::gxdecode::DlDepth;
                s_meshQueue(mesh);pos+=mesh->original.size();start=pos;continue;
            }
        }
        const size_t len=cmdLengthFast(base+pos,size-pos,s_vtxWalk);
        if(!len||len>size-pos)break;
        if(base[pos]==0x08)cpVtxWrite(s_vtxWalk,base[pos+1],be32(base+pos+2));
        lengths.push_back(u32(len));pos+=len;
        if(pos-start>=65536 || lengths.size()>=4097) {
            decodedSpan(base+start,u32(pos-start),lengths,flags);start=pos;flags=rlnx::gxdecode::DlDepth;
        }
    }
    decodedSpan(base+start,u32(pos-start),lengths,flags);
}
size_t walkBufDecoded(const u8* p,size_t n) {
    // RL-NX (Stage101): coalesce immediate commands into raw s_decPayBuf without vector::resize zero-fill.
    if (s_decLens.capacity() < 4098) s_decLens.reserve(4098);
    size_t pos=0;
    while(pos<n) {
        const size_t len=cmdLengthFast(p+pos,n-pos,s_vtxWalk);
        if(!len||len>n-pos)break;
        const u8 op=p[pos];
        if(op==0x08)cpVtxWrite(s_vtxWalk,p[pos+1],be32(p+pos+2));
        if(op==0x40) {
            flushDecodedLocal();
            walkDlDecoded(be32(p+pos+1),be32(p+pos+5));
            pos+=len;
        } else if (len > kDecPayCap) {
            flushDecodedLocal();
            u32 meta[2] = {1u, u32(len)};
            if (s_decodedSink) s_decodedSink(p+pos, u32(len), meta, 8u);
            pos+=len;
        } else {
            if(s_decPayLen+len>16384 || s_decLens.size()>=4097) flushDecodedLocal();
            memcpy(s_decPayBuf+s_decPayLen,p+pos,len);
            s_decPayLen+=len;
            s_decLens.push_back(u32(len));
            if(op==0x61) {
                const u8 reg=p[pos+1];
                if(reg==0x45 || reg==0x47 || reg==0x48) flushDecodedLocal();
            }
            pos+=len;
        }
    }
    return pos;
}
void walkDl(u32 addr, u32 size) {
    const u8* base = physPtr(addr, size);
    if (!base) {
        logf("gx", "display list outside memory: %08X size %X", addr, size);
        return;
    }
    size_t pos = 0;
    while (pos < size) {
        const size_t len = cmdLength(base + pos, size - pos, s_vtxWalk);
        if (!len || pos + len > size) break;
        if (base[pos] == 0x08) cpVtxWrite(s_vtxWalk, base[pos + 1], be32(base + pos + 2));
        pos += len;
    }
    s_dlSink(base, size);
}
size_t walkBuf(const u8* p, size_t n) {
    if (s_decodedSink && (rlnxGxTranslatorActive() || rlnxGxDecodedOn())) return walkBufDecoded(p,n); // RL-NX: Stage 67.
    size_t pos = 0, start = 0;
    while (pos < n) {
        const size_t len = cmdLength(p + pos, n - pos, s_vtxWalk);
        if (!len || pos + len > n) break;
        const u8 op = p[pos];
        if (op == 0x08) {
            cpVtxWrite(s_vtxWalk, p[pos + 1], be32(p + pos + 2));
        } else if (op == 0x40) {
            if (pos > start) s_chunkSink(p + start, u32(pos - start));
            walkDl(be32(p + pos + 1), be32(p + pos + 5));
            start = pos + len;
        }
        pos += len;
    }
    if (pos > start) s_chunkSink(p + start, u32(pos - start));
    return pos;
}
void gpWalk(const u8* src, size_t n) {
    if (s_walkHead == s_walkCmd.size()) {
        const size_t pos = walkBuf(src, n);
        if (pos < n) {
            s_walkCmd.assign(src + pos, src + n);
            s_walkHead = 0;
        }
    } else {
        s_walkCmd.insert(s_walkCmd.end(), src, src + n);
        const size_t avail = s_walkCmd.size() - s_walkHead;
        const size_t pos = walkBuf(s_walkCmd.data() + s_walkHead, avail);
        s_walkHead += pos;
        if (s_walkHead == s_walkCmd.size()) {
            s_walkCmd.clear();
            s_walkHead = 0;
        } else if (s_walkHead >= 4096) {
            s_walkCmd.erase(s_walkCmd.begin(), s_walkCmd.begin() + ptrdiff_t(s_walkHead));
            s_walkHead = 0;
        }
    }
}

// Feed the bytes between the CP read and write pointers to the command splitter. With the
// breakpoint enabled the GP stops when its read pointer reaches it (the game keeps one trailing
// its own write pointer and moves it from the breakpoint interrupt).
// RL-NX (Stage152): Single-check linear halted-burst window (covers 99.7% of 32B bursts in gxNativeFifoAppend /
// gxGatherBurst without evaluating the 13-condition active-raw guard or wrap/OVF checks). Strictly preserves MEM1 copy.
struct GpFastWin {
    u32 remain = 0;
    u32 wp = 0;
    u32 wrap = 0;
    u8* mem1 = nullptr;
};
GpFastWin s_gpFast{};
__attribute__((always_inline)) inline void gpFastInvalidate() noexcept { s_gpFast.remain = 0; }
inline void gpFastTryArm(u32 wp) noexcept {
    // RL-NX (Stage159/160): Arm GpFastWin even when CR_OVFINT/CR_UNFINT are enabled or a zero-copy MEM1 span
    // is in flight by clamping `remain` so we cannot cross s_cpHi, s_cpLo, s_cpRp, or in-flight s_cpRpVis.
    if ((s_cpCr & CR_LINK) &&
        s_piEnd > s_piBase && s_cpEnd == s_piEnd && s_cpBase == s_piBase &&
        s_cpWp == wp && wp >= s_piBase && wp < s_piEnd && s_piEnd <= kGuestRamSize &&
        (!(s_cpCr & CR_READ) || (s_bpHit && (s_cpCr & CR_BP) && s_cpRp == s_cpBp))) {
        u32 maxRem = s_piEnd - wp; // stops strictly before wrap (s_piEnd + 32)
        if (s_mem1SpanCount) {
            if (s_gpReadPos) mem1SpanPrune(s_gpReadPos());
            for (u32 i = 0; i < s_mem1SpanCount; ++i) {
                const auto& sp = s_mem1Spans[(s_mem1SpanHead + i) & (kMem1SpanCap - 1u)];
                if (wp >= sp.start && wp < sp.end) {
                    s_gpFast.remain = 0;
                    return;
                }
                if (sp.start > wp) {
                    const u32 toSp = (sp.start - wp) & ~31u;
                    if (toSp < maxRem) maxRem = toSp;
                }
            }
        }
        if (s_cpCr & (CR_OVFINT | CR_UNFINT)) {
            if (s_cpRp > wp) {
                const u32 toRp = (s_cpRp - wp) & ~31u;
                if (toRp <= 32u) { s_gpFast.remain = 0; return; }
                if (toRp - 32u < maxRem) maxRem = toRp - 32u;
            }
            const u32 dist = cpDistance();
            if ((s_cpCr & CR_OVFINT) && dist <= s_cpHi) {
                const u32 room = (s_cpHi - dist) & ~31u;
                if (room < maxRem) maxRem = room;
            }
            if ((s_cpCr & CR_UNFINT) && dist < s_cpLo) {
                const u32 room = (s_cpLo - dist > 0u) ? ((s_cpLo - dist - 1u) & ~31u) : 0u;
                if (room < maxRem) maxRem = room;
            }
        }
        if (maxRem >= 32u) {
            s_gpFast.wp = wp;
            s_gpFast.wrap = s_piWp & 0x20000000u;
            s_gpFast.mem1 = g_ram + wp;
            s_gpFast.remain = maxRem;
            return;
        }
    }
    s_gpFast.remain = 0;
}

void cpRun() {
    gpFastInvalidate(); // RL-NX (Stage152)
    if (!(s_cpCr & CR_READ)) return;  // GP FIFO reading disabled
    if (!s_cpEnd || s_cpEnd <= s_cpBase) return;
    int guard = 0;
    while (s_cpRp != s_cpWp && guard++ < 1000000) {
        if ((s_cpCr & CR_BP) && s_cpRp == s_cpBp) {
            flushDecodedLocal(); // RL-NX (Stage100)
            flushRawLocal();     // RL-NX (Stage102)
            if (!s_bpHit) {
                s_bpHit = true;
                cpUpdateIrq();
            }
            break;
        }
        // contiguous run up to the write pointer or the end of the buffer
        u32 stop = s_cpWp > s_cpRp ? s_cpWp : s_cpEnd + 32;
        if ((s_cpCr & CR_BP) && s_cpBp > s_cpRp && s_cpBp < stop) stop = s_cpBp;
        const u32 n = stop - s_cpRp;
#if defined(__SWITCH__)
        // RL-NX (Stage110): Direct MEM1 pointer fast path in cpRun() avoids physPtr() call per chunk.
        const u8* src = (s_cpRp + n <= kGuestRamSize) ? (g_ram + s_cpRp) : physPtr(s_cpRp, n);
#else
        const u8* src = physPtr(s_cpRp, n);
#endif
        if (!src) {
            logf("gx", "CP FIFO outside memory: rp %08X wp %08X", s_cpRp, s_cpWp);
            s_cpRp = s_cpWp;
            break;
        }
        const u32 oldRp = s_cpRp; // RL-NX (Stage160)
        s_cpRp += n;
        if (s_cpRp >= s_cpEnd + 32) s_cpRp = s_cpBase;
        // RL-NX (9.57/Stage160): with the GP thread on, hand large MEM1 chunks zero-copy via kMem1SpanBit.
        if (s_gpAsync) {
            if (s_gpRaw) {
#if defined(__SWITCH__)
                if (src == g_ram + oldRp && n >= 256u && cpLagActive()) {
                    // RL-NX (Stage172): in pieces. The game still sees the read pointer move once, after the last one.
                    u64 pos = 0;
                    for (u32 at = 0; at < n;) {
                        const u32 left = n - at, len = left < kMem1PieceBytes + 256u ? left : kMem1PieceBytes;
                        pos = rlnxBridgeAppendMem1Span(oldRp + at, len);
                        mem1SpanPush(pos, oldRp + at, oldRp + at + len); // RL-NX (Stage161)
                        at += len;
                    }
                    cpLagPushPos(s_cpRp, pos);
                } else
#endif
                pushRawLocal(src, n, s_cpRp);  // RL-NX (Stage102/109): direct raw FIFO push
            } else gpWalk(src, n);
            continue;
        }
        parseChunk(src, n);
    }
    if ((s_cpCr & (CR_OVFINT | CR_UNFINT)) || s_bpHit) cpUpdateIrq();
}

u32 regPair(u32 lo, u32 hi) { return (u32(s_cpReg[hi / 2] & 0x3FF) << 16) | s_cpReg[lo / 2]; }

// RL-NX: R2_DRAW_CALLER - which guest function writes the stream's draw commands (a draw opcode 0x80..0xBF
// or a display-list call 0x40), counted and logged once per window by gxDrawCallerLog. The writes happen
// inside recompiled guest code, so curCtx().curFn is the game function that submits the picture: at the
// title the image layer is missing while the text/icons are submitted, and this names the function that
// submits each half.
bool s_callerOn = false;
std::unordered_map<u32, u32> s_callerCount;

}  // namespace

GxStats& gxStats() { return s_stats; }
void gxSetSink(GxSink sink) { s_sink = sink; }
void gxSetSyncHook(void (*hook)()) { s_syncHook = hook; }
// RL-NX (9.53): see gx_fifo.h
void (*s_peBarrierHook)(int) = nullptr;
void gxSetPeBarrierHook(void (*hook)(int kind)) { s_peBarrierHook = hook; }
void gxPeBarrier(int kind) {
    // RL-NX (9.57): with the GP thread on, the worker has run everything before a PE event it posted (and
    // fenced the renderer), so nothing waits here; a PE register access only looks for posted events.
    if (s_gpAsync) {
        if (kind == 2) {
            gxGpKick();
            gxGpPoll();
        }
        return;
    }
    if (s_peBarrierHook) s_peBarrierHook(kind);
}

// RL-NX (9.57): the GP thread (gx_fifo.h)
void gxSetGpThread(GxChunkSink sink, GxChunkSink dlSink, void (*kick)(), void (*drainAll)(), void (*fence)()) {
    s_chunkSink = sink;
    s_dlSink = dlSink;
    s_gpKickHook = kick;
    s_gpDrainAll = drainAll;
    s_gpFence = fence;
}
void gxGpSetAsync(bool on) {
    if (on && !s_chunkSink) return;
    gxGpPoll();  // events the worker posted before it went idle
    if (on == s_gpAsync) return;
    // The worker is idle: hand the partial command and the vertex state over to the thread that splits next.
    // RL-NX (Stage 6): in raw mode the worker splits with s_cmd/s_vtx, the same state the game thread uses with the
    // GP thread off, so nothing moves.
    flushDecodedLocal(); // RL-NX (Stage100)
    flushRawLocal();     // RL-NX (Stage102)
    walkCmdCompact();
    cpLagClear();  // RL-NX (Stage 11): the worker is idle, nothing pending
    if (s_gpRaw) {
    } else if (on) {
        s_walkCmd.swap(s_cmd);
        s_cmd.clear();
        s_vtxWalk = s_vtx;
    } else {
        s_cmd.swap(s_walkCmd);
        s_walkCmd.clear();
    }
    s_gpAsync = on;
}
bool gxGpAsync() { return s_gpAsync; }
// RL-NX (Stage 6): raw mode (see s_gpRaw). Game thread, with the worker drained: the splitting state moves between
// the walker (s_walkCmd/s_vtxWalk) and the worker's parseChunk (s_cmd/s_vtx) only while the GP thread is on.
void gxSetGpDrain(void (*drain)(), void (*waitPos)(u64)) { s_gpDrainBridge = drain; s_gpWaitPos = waitPos; }
void gxGpSetRaw(bool on) {
    if (on == s_gpRaw) return;
    flushDecodedLocal(); // RL-NX (Stage100)
    flushRawLocal();     // RL-NX (Stage102)
    walkCmdCompact();
    cpLagClear();  // RL-NX (Stage 11): switched with the worker drained: nothing pending
    if (s_gpAsync) {
        gxGpPoll();
        if (on) {  // walker -> worker: the worker's s_vtx already follows every CP write it ran
            s_cmd.swap(s_walkCmd);
            s_walkCmd.clear();
        } else {   // worker -> walker
            s_walkCmd.swap(s_cmd);
            s_cmd.clear();
            s_vtxWalk = s_vtx;
        }
    }
    s_gpRaw = on;
}
bool gxGpRaw() { return s_gpRaw; }
// RL-NX (Stage173): only gxGpParse (the worker, raw chunks) knows the opcode; the walkers and the direct parser do not get it.
void gxGuardMemory(u32 phys, u32 len) { mem1SpanGuard(phys, len); } // RL-NX (Stage173)
bool gxTilePacketsOk() {
    static const bool allowed = [] { const char* v = getenv("R2_TILE_PACKETS"); return !v || *v != '0'; }();
#if defined(RL_NX_PCTEST)
    extern bool g_pcSide; // R2_COMPARE
    if (!g_pcSide) return false;
#endif
    return allowed && s_gpAsync && s_gpRaw && s_chunkSink != nullptr;
}
// RL-NX (Stage 11): CP LAG (see s_cpLag). gxSetCpLag: game thread, with the worker drained (bridgeApplyWanted).
void gxSetGpProgress(u64 (*writePos)(), u64 (*readPos)()) {
    s_gpWritePos = writePos;
    s_gpReadPos = readPos;
}
void gxSetCpLag(bool on) {
    cpLagClear();
    s_cpLag = on;
}
bool gxCpLag() { return s_cpLag; }
void gxGpParse(const u8* p, u32 n) {
    if (!p) {
        s_cmd.clear();
        return;
    }
    s_gpParsing = true;
    parseChunk(p, n);  // whole commands only (the walker), so s_cmd stays empty
    s_gpParsing = false;
}
// RL-NX (9.57): a display list the walker copied (execute's CALL_DL case, on the copy)
void gxGpParseDl(const u8* p, u32 n) {
#ifdef __SWITCH__
    gfx::BridgeWorkScope timing(gfx::BridgeWork::DisplayList);  // RL-NX: queued expanded list.
#endif
    s_gpParsing = true;
    s_stats.dl++;
    size_t pos = 0;
    while (pos < n) {
        const size_t len = cmdLength(p + pos, n - pos);
        if (!len || pos + len > n) break;
        execute(p + pos, len, 1);
        pos += len;
    }
    s_gpParsing = false;
}
// RL-NX: Stage 67 no cmdLength/partial-buffer pass on this worker path. execute retains
// CP state, recent-command diagnostics, PE fences/events and the existing renderer sink.
// RL-NX: Stage 67 execution marker distinguishes actual use from merely selecting the row.
void gxGpDecoded(const u8* p,u32 n) {
    static u64 batches=0;
    if(++batches==1)logf("gx-decoded","GX DECODED producer snapshots executed: no worker cmdLength pass");
    s_gpParsing=true;
    const bool ok=rlnx::gxdecode::visit({p,n},[](const u8* cmd,u32 len,bool dl){execute(cmd,len,dl?1:0);},[]{++s_stats.dl;});
    s_gpParsing=false;
    if(!ok)fatal("invalid decoded GP snapshot");
}
void gxSetDecodedSink(GxDecodedSink sink) { s_decodedSink=sink; }
void gxFlushDecoded() { flushDecodedLocal(); } // RL-NX (Stage100)
// RL-NX: Stage75 geometry has no CP/PE commands. Unsupported draw policies replay immutable original draws.
// RL-NX: Stage75 live-safe admission switch; queued immutable leases always complete in order.
extern "C" void rlnxGxMeshesSet(int on){rlnx::gxmesh::enabled.store(on!=0,std::memory_order_relaxed);logf("gx-mesh","GX MESHES %s (R2_GX_MESHES / - menu GX MESHES)",on?"on":"off");}
extern "C" int rlnxGxMeshesOn(){return rlnx::gxmesh::enabled.load(std::memory_order_relaxed);}
extern "C" void rlnxGxMeshesTotals(uint64_t* out){for(unsigned i=0;i<9;++i)out[i]=rlnx::gxmesh::counters[i].load(std::memory_order_relaxed);}
void gxSetMeshSink(void(*queue)(rlnx::gxmesh::Mesh*),bool(*run)(rlnx::gxmesh::Mesh*)){s_meshQueue=queue;s_meshExecute=run;}
void gxSetMeshCanAccept(bool(*fn)(u8)){s_meshCanAccept=fn;} // RL-NX (Stage104)
void gxGpMesh(rlnx::gxmesh::Mesh* mesh){
    s_gpParsing=true;
    if(s_meshExecute&&s_meshExecute(mesh)){
        s_stats.draws+=mesh->draws.size();for(const auto& d:mesh->draws)s_stats.vertices+=d.vertices;
    }else{
        rlnx::gxmesh::counters[5].fetch_add(1,std::memory_order_relaxed);
        size_t pos=0,j=0;while(pos<mesh->original.size()){
            const auto n=mesh->original[pos]?3+mesh->draws[j++].vertices*mesh->stride:1;
            execute(mesh->original.data()+pos,n,1);pos+=n;
        }
    }
    s_gpParsing=false;
}
void gxGpPoll() {
    const u32 t = s_gpTokSeq.load(std::memory_order_acquire);
    const u32 ti = s_gpTokIrqSeq.load(std::memory_order_acquire);
    const u32 f = s_gpFinSeq.load(std::memory_order_acquire);
    if (t != s_gpTokSeen || ti != s_gpTokIrqSeen) {
        const bool irq = ti != s_gpTokIrqSeen;
        s_gpTokSeen = t;
        s_gpTokIrqSeen = ti;
        peToken(u16(s_gpTokVal.load(std::memory_order_relaxed)), irq);  // the latest value, as the register holds
    }
    // RL-NX (Stage134): Deliver one PE_FINISH at a time only when the previous latch has been acked.
    // Prevents back-to-back GXSetDrawDone calls during level-quit (f_7FD462B4) from coalescing and hanging inFlightFrames.
    if (f != s_gpFinSeen && !peFinishPending()) {
        s_gpFinSeen++;
        peFinish();
    }
}
void gxGpKick() {
#ifdef __SWITCH__
    if (s136::on(s136::Detail)) s136::fifoKick();
#endif
    flushDecodedLocal(); // RL-NX (Stage100): publish coalesced commands before kicking worker.
    flushRawLocal();     // RL-NX (Stage102): publish coalesced raw bursts before kicking worker.
    if (s_gpAsync && s_gpKickHook) s_gpKickHook();
}
void gxInit() {
    s_log = envFlag("R2_GX_LOG");
    s_callerOn = envFlag("R2_DRAW_CALLER");  // RL-NX: the guest functions that submit draws
    if (const char* v = getenv("R2_FAST_PIPE")) s_fastPipe = *v != '0';  // RL-NX (Stage 4): menu.cfg / boot.cfg
    // RL-NX (Stage 6): menu.cfg / boot.cfg. RL-NX (Stage 11): this runs after the bridge logged the GP raw state at its
    // start (hwInit), so a saved GP RAW = 0 used to switch the walker back on silently: say so here.
    if (const char* v = getenv("R2_GP_RAW")) {
        s_gpRaw = *v != '0';
        logf("gfx", "GP raw split: %s from R2_GP_RAW (menu.cfg / boot.cfg)", s_gpRaw ? "on" : "off, the game thread walks");
    }
    if (const char* v = getenv("R2_CP_LAG")) s_cpLag = *v != '0';  // RL-NX (Stage 11)
    logf("gfx", "CP lag: %s (R2_CP_LAG / - menu CP LAG; only with GP RAW on)", s_cpLag ? "on, CP reads report the worker's progress" : "off, CP reads drain the worker");
    if (const char* v = getenv("R2_FIFO_LOG")) s_cmdLog = atoi(v);
    gxGatherRefresh();  // RL-NX (9.53): R2_DRAW_CALLER needs every pipe write, so it keeps the slow path
}

// --- gather pipe ------------------------------------------------------------------------
// The CPU's write-gather buffer: memory sees 32-byte bursts (the SDK pads with NOPs to flush).
namespace {
u8 (&s_gp)[64] = s_gpBuf;
// RL-NX (9.53): the fill level is ctx.h's g_gpCur (the inline gather pipe bumps it), not a length; these keep
// the old name for the code below and the save state.
inline u32 gpLen() { return u32(g_gpCur - s_gp); }
inline void gpSetLen(u32 n) { g_gpCur = s_gp + n; }

// RL-NX (Stage149): why 32-byte bursts leave the inline fast paths. Cumulative, single writer (the game thread
// owns the gather pipe), relaxed load+store instead of an atomic add. Printed as [pm-149] with PERF LOG.
// Entry: inline guard missed in gxGatherBurst / small append, or the append tail loop. Outcome: what burst32 did.
// Guard: first linked fast-path condition that failed inside burst32.
enum B149 { BGatherMiss, BSmallMiss, BLoop, BLost, BUnlinked, BFastDual, BFastPush, BFastWalk, BHalted, BCpRun,
            GNoRead, GBp, GRp, GWp, GAsync, BCount149 };
std::atomic<u64> s_b149[BCount149];
inline void b149(B149 k) { s_b149[k].store(s_b149[k].load(std::memory_order_relaxed) + 1, std::memory_order_relaxed); }

void burst32(const u8* src32) {
    gpFastInvalidate(); // RL-NX (Stage152)
    const u32 wp = s_piWp & 0x03FFFFE0;
    mem1SpanGuard(wp, 32u); // RL-NX (Stage160)
#if defined(__SWITCH__)
    u8* dst = (wp + 32u <= kGuestRamSize) ? (g_ram + wp) : physPtr(wp, 32);
#else
    u8* dst = physPtr(wp, 32);
#endif
    if (!dst || !s_piEnd) {
        b149(BLost);  // RL-NX (Stage149)
        static int n = 0;
        if (n++ < 8) logf("gx", "gather pipe burst lost: no CPU FIFO (base %08X end %08X wp %08X)", s_piBase, s_piEnd, s_piWp);
        return;
    }
    u32 nwp = wp + 32;
    u32 wrap = s_piWp & 0x20000000u;
    if (nwp >= s_piEnd + 32) {  // past the end of the buffer: wrap
        nwp = s_piBase;
        wrap ^= 0x20000000u;
    }
    s_piWp = nwp | wrap;
    if (s_cpCr & CR_LINK) {  // linked: each burst also advances the GP's write pointer
        const u32 prevWp = s_cpWp;
        s_cpWp += 32;
        if (s_cpWp >= s_cpEnd + 32) s_cpWp = s_cpBase;
        // RL-NX (Stage100/102/106/111/127): fast path for linked active GP FIFO. Fused NEON dual-copy into
        // MEM1 + g_rlnxRawFast eliminates separate memcpy + pushRawLocal32 call overhead on every 32B burst.
        if ((s_cpCr & CR_READ) && (!(s_cpCr & CR_BP) || prevWp != s_cpBp) && s_cpEnd > s_cpBase && s_cpRp == prevWp && prevWp == wp && s_gpAsync) [[likely]] {
            s_cpRp = s_cpWp;
            if (s_gpRaw) {
                u8* cur = g_rlnxRawFast.cur;
                if (s_chunkSink && cur && cur + 32u <= g_rlnxRawFast.limit) [[likely]] {
                    b149(BFastDual);  // RL-NX (Stage149)
                    copy32xN_dual(dst, cur, src32, 32u);
                    g_rlnxRawFast.cur = cur + 32u;
                    g_rlnxRawFast.len += 32u;
                    g_rlnxRawFast.wrLocal += 32u;
                    // RL-NX (Stage134): headPtr store deferred to rawFastSync(); cpLagPushPos deferred to window-end / gxCpRead.
                } else {
                    b149(BFastPush);  // RL-NX (Stage149): no sink or the raw fast window is full
                    copy32xN(dst, src32, 32u);
                    pushRawLocal32(src32, s_cpRp);
                }
            } else {
                b149(BFastWalk);  // RL-NX (Stage149)
                copy32xN(dst, src32, 32u);
                gpWalk(src32, 32);
            }
            return;
        }
        // RL-NX (Stage149): first linked fast-path condition that failed (evaluated only on this slow path).
        b149(!(s_cpCr & CR_READ) ? GNoRead : ((s_cpCr & CR_BP) && prevWp == s_cpBp) ? GBp :
             (s_cpEnd <= s_cpBase || s_cpRp != prevWp) ? GRp : prevWp != wp ? GWp : GAsync);
        copy32xN(dst, src32, 32u);
        // RL-NX (Stage117): When already halted at breakpoint (or CR_READ off), cpRun() cannot advance s_cpRp;
        // avoid entering cpRun() on every 32B burst and only evaluate watermarks if OVF/UNF IRQ is enabled.
        if (!(s_cpCr & CR_READ) || (s_bpHit && (s_cpCr & CR_BP) && s_cpRp == s_cpBp)) {
            b149(BHalted);  // RL-NX (Stage149)
            if (s_cpCr & (CR_OVFINT | CR_UNFINT)) cpUpdateIrq();
            return;
        }
        b149(BCpRun);  // RL-NX (Stage149)
        cpRun();
        return;
    }
    b149(BUnlinked);  // RL-NX (Stage149): display-list recording or an unlinked FIFO
    copy32xN(dst, src32, 32u);
}
void burst() { burst32(s_gp); }
// RL-NX (Stage150): burst32's linked halted case, inlined for gxGatherBurst and the small append. [pm-149] showed
// 1,900-4,500 bursts per frame reach burst32 only because the GP is parked at the game's trailing breakpoint.
// Same guard order and effects as burst32: the linked fast path cannot hold here (it needs rp == prevWp != bp, or
// CR_READ), so only the halted branch applies. Advances s_piWp (with the wrap bit) and s_cpWp, copies to MEM1,
// and evaluates watermarks only when OVF/UNF interrupts are on. Returns false to fall back to burst32.
inline bool haltedBurst(u32 wp) {
    if ((s_cpCr & CR_LINK) && s_piEnd && wp + 32u <= kGuestRamSize &&
        (!(s_cpCr & CR_READ) || (s_bpHit && (s_cpCr & CR_BP) && s_cpRp == s_cpBp))) [[likely]] {
        mem1SpanGuard(wp, 32u); // RL-NX (Stage160)
        u32 nwp = wp + 32u;
        u32 wrap = s_piWp & 0x20000000u;
        if (nwp >= s_piEnd + 32u) {
            nwp = s_piBase;
            wrap ^= 0x20000000u;
        }
        s_piWp = nwp | wrap;
        s_cpWp += 32;
        if (s_cpWp >= s_cpEnd + 32) s_cpWp = s_cpBase;
        b149(BHalted);
        copy32xN(g_ram + wp, s_gp, 32u);
        if (s_cpCr & (CR_OVFINT | CR_UNFINT)) cpUpdateIrq();
        gpFastTryArm(nwp); // RL-NX (Stage159): always arm watermark-clamped linear window for subsequent halted bursts
        return true;
    }
    return false;
}
}  // namespace
// RL-NX (Stage149): cumulative burst totals for perfmon_switch.cpp [pm-149] (15 values, B149 order).
extern "C" void rlnxBurstTotals(uint64_t* out) {
    for (unsigned i = 0; i < BCount149; ++i) out[i] = s_b149[i].load(std::memory_order_relaxed);
}

#if defined(RL_NX_PCTEST)
// RL-NX (Stage181): R2_YAVIN_VERIFY: the bytes that went through the gather pipe since gxPcTapPos, read back from the ring
// (every burst is stored there) and the pipe's rest.
u32 gxPcTapPos(u32& pending) { pending = gpLen(); return s_piWp & 0x03FFFFE0u; }
void gxPcTapRead(u32 pos, u32 pending, std::vector<u8>& out) {
    const u32 end = s_piWp & 0x03FFFFE0u;
    out.clear();
    if (end < pos) { out.insert(out.end(), g_ram + pos, g_ram + s_piEnd + 32u); pos = s_piBase; }
    out.insert(out.end(), g_ram + pos, g_ram + end);
    out.insert(out.end(), s_gp, s_gp + gpLen());
    out.erase(out.begin(), out.begin() + pending);
}
#endif
// RL-NX (Stage184): the bytes of a short piece of the pipe's stream, read back from the FIFO in MEM1 (every burst is stored
// there, whoever parses it) and the pipe's rest. 0: more than `max`, or not to be had.
u32 gxTapPos(u32& pending) { pending = gpLen(); return s_piWp & 0x03FFFFE0u; }
u32 gxTapRead(u32 pos, u32 pending, u8* out, u32 max) {
    const u32 end = s_piWp & 0x03FFFFE0u, rest = gpLen(), room = max + 64u;
    u8 b[1024];
    if (room > sizeof b) return 0;
    u32 n = 0;
    if (end < pos) {                                // round the FIFO's end
        const u32 stop = s_piEnd + 32u;
        if (stop < pos || stop > kGuestRamSize || stop - pos > room) return 0;
        n = stop - pos; memcpy(b, g_ram + pos, n); pos = s_piBase;
    }
    if (end < pos || end > kGuestRamSize || n + (end - pos) + rest > room) return 0;
    memcpy(b + n, g_ram + pos, end - pos); n += end - pos;
    memcpy(b + n, s_gp, rest); n += rest;
    if (n < pending || n - pending > max) return 0;
    memcpy(out, b + pending, n - pending);
    return n - pending;
}
// RL-NX: Caller checks readiness before its first side effect. Debug caller attribution uses the original.
bool gxNativeFifoReady() { return g_oracleIo || (s_fastPipe && !s_callerOn); }
// Stage137: the uncommitted raw window owns the packet until finish. Require
// a single linear run in both rings, no breakpoint in the run, and room even
// for the partial tail. A failed leaf leaves the producer cursor untouched.
u8* gxPacketSpace(u8* scratch, u32 bytes) {
#ifdef __SWITCH__
    if (!g_oracleIo && s136::on(s136::Pack) && bytes>=32 && bytes<=16384 &&
        (s_cpCr & (CR_LINK|CR_READ))==(CR_LINK|CR_READ) &&
        s_gpAsync && s_gpRaw && s_chunkSink && s_piEnd && s_cpEnd==s_piEnd &&
        s_cpBase==s_piBase && s_cpEnd>s_cpBase) {
        const u32 wp=s_piWp & 0x03FFFFE0u, prefix=gpLen();
        if (prefix<32 && s_cpRp==wp && s_cpWp==wp && wp>=s_piBase &&
            wp+bytes+prefix<=s_piEnd && wp+bytes+prefix<=kGuestRamSize &&
            (!(s_cpCr & CR_BP) || (s136::on(s136::Stage138) && !s_bpHit &&
              (s_cpBp<wp || s_cpBp>=wp+bytes+prefix)))) {
            // RL-NX (Stage161c): Guard MEM1 span BEFORE loading g_rlnxRawFast.cur (drain nulls cur).
            mem1SpanGuard(wp, (prefix + bytes + 31u) & ~31u);
            auto* cur=g_rlnxRawFast.cur;
            if (cur && g_rlnxRawFast.limit>=cur && size_t(g_rlnxRawFast.limit-cur)>=bytes+prefix) {
                if (s_cpCr & CR_BP) s136::note138(s136::BpSpace);
                if (prefix) memcpy(cur,s_gp,prefix);
                return cur+prefix;
            }
        }
    }
#endif
    return scratch;
}
void gxPacketFinish(u8* packet, u8* scratch, u32 bytes) {
    gpFastInvalidate(); // RL-NX (Stage152)
    if (packet==scratch) {
#ifdef __SWITCH__
        // Stage 142. Only committed scratch packets can take this path.
        // Combine the pending prefix and packet straight into a linear MEM1
        // run. Never expose an uncommitted reservation to guest memory.
        const bool linked = (s_cpCr & CR_LINK) != 0;
        const u32 wp = s_piWp & 0x03FFFFE0u;
        const u32 prefix = gpLen();
        const u32 run = (prefix+bytes) & ~31u;
        if (!g_oracleIo && bytes>=32 && bytes<=16384 && prefix<32 &&
            s_piEnd>s_piBase && wp>=s_piBase && wp+run<=s_piEnd && wp+run<=kGuestRamSize &&
            (!linked || (s_cpBase==s_piBase && s_cpEnd==s_piEnd && s_cpWp==wp &&
             (!(s_cpCr & CR_READ) || (s_bpHit && (s_cpCr & CR_BP) && s_cpRp==s_cpBp)))) &&
            s136::on(s136::Stage138) && s136::on(s136::Pack)) {
            mem1SpanGuard(wp, run); // RL-NX (Stage160)
            u8* dst = g_ram+wp;
            if (prefix) {
                copySmall32(dst,s_gp,prefix);
                copySmall32(dst+prefix,packet,32-prefix);
                if (run>32) copy32xN(dst+32,packet+32-prefix,run-32);
            } else {
                copy32xN(dst,packet,run);
            }
            const u32 tail = bytes+prefix-run;
            if (tail) copySmall32(s_gp,packet+run-prefix,tail);
            gpSetLen(tail);
            s_piWp = (s_piWp & 0x20000000u) | (wp+run);
            if (linked) {
                s_cpWp = wp+run;
                if (s_cpCr & (CR_OVFINT|CR_UNFINT)) cpUpdateIrq(); // RL-NX (Stage160)
                gpFastTryArm(wp+run); // RL-NX (Stage160): keep GpFastWin armed after packet commit
            }
            s_stats.bytes += run;
            s136::add(s136::FifoBytes,bytes);
            s136::note138(linked ? s136::Halted : s136::Unlinked,run);
            return;
        }
#endif
        return gxNativeFifoAppend(packet,bytes);
    }
#ifdef __SWITCH__
    const u32 total=gpLen()+bytes, run=total & ~31u;
    auto* cur=g_rlnxRawFast.cur;
    const u32 wp=s_cpWp;
    copy32xN(g_ram+wp,cur,run);
    if (total!=run) memcpy(s_gp,cur+run,total-run);
    gpSetLen(total-run);
    s_piWp=(s_piWp & 0x20000000u) | (wp+run);
    s_cpWp=s_cpRp=wp+run;
    s_stats.bytes+=run;
    g_rlnxRawFast.cur+=run;
    g_rlnxRawFast.len+=run;
    g_rlnxRawFast.wrLocal+=run;
    s136::add(s136::FifoBytes,bytes);
    s136::add(s136::DirectBytes,run);
#endif
}
// RL-NX (Stage154): Direct-to-MEM1 halted-GP reservation for guaranteed-commit packets.
// Eliminates stack scratch[] + copy32xN double-copy on all ~2,505 Hoth terrain tiles/frame.
u8* gxCommitSpace(u8* scratch, u32 bytes, bool& haltedDirect) {
    haltedDirect = false;
#ifdef __SWITCH__
    const bool linked = (s_cpCr & CR_LINK) != 0;
    const u32 wp = s_piWp & 0x03FFFFE0u;
    const u32 prefix = gpLen();
    // RL-NX (Stage166): Allow up to 128 KiB direct-to-MEM1 commits so continueTiles141 batches (up to ~78 KiB) skip double-copy.
    if (!g_oracleIo && bytes >= 32u && bytes <= 131072u && prefix < 32u &&
        s_piEnd > s_piBase && wp >= s_piBase && wp + prefix + bytes <= s_piEnd &&
        wp + prefix + bytes <= kGuestRamSize &&
        (!linked || (s_cpBase == s_piBase && s_cpEnd == s_piEnd && s_cpWp == wp &&
         (!(s_cpCr & CR_READ) || (s_bpHit && (s_cpCr & CR_BP) && s_cpRp == s_cpBp)))) &&
        s136::on(s136::Stage138) && s136::on(s136::Pack)) {
        mem1SpanGuard(wp, (prefix + bytes + 31u) & ~31u); // RL-NX (Stage160)
        if (prefix) copySmall32(g_ram + wp, s_gp, prefix);
        haltedDirect = true;
        return g_ram + wp + prefix;
    }
#endif
    return gxPacketSpace(scratch, bytes);
}
void gxCommitFinish(u8* packet, u8* scratch, u32 bytes, bool haltedDirect) {
#ifdef __SWITCH__
    if (haltedDirect) {
        gpFastInvalidate();
        const bool linked = (s_cpCr & CR_LINK) != 0;
        const u32 wp = s_piWp & 0x03FFFFE0u;
        const u32 prefix = gpLen();
        const u32 total = prefix + bytes;
        const u32 run = total & ~31u;
        const u32 tail = total - run;
        if (tail) copySmall32(s_gp, g_ram + wp + run, tail);
        gpSetLen(tail);
        s_piWp = (s_piWp & 0x20000000u) | (wp + run);
        if (linked) {
            s_cpWp = wp + run;
            if (s_cpCr & (CR_OVFINT | CR_UNFINT)) cpUpdateIrq(); // RL-NX (Stage160)
            gpFastTryArm(wp + run); // RL-NX (Stage160): keep GpFastWin armed after direct commit
        }
        s_stats.bytes += run;
        s136::add(s136::FifoBytes, bytes);
        s136::note138(linked ? s136::Halted : s136::Unlinked, run);
        return;
    }
#endif
    gxPacketFinish(packet, scratch, bytes);
}
void gxNativeFifoAppend(const u8* bytes,u32 length) {
    if(g_oracleIo)return;
#ifdef __SWITCH__
    s136::add(s136::FifoBytes,length);
#endif
    // RL-NX (Stage130): Single-shot fast path for <=32B GX packets (BP/CP/XF/DL) using the 64B s_gp buffer.
    // Eliminates head+tail split and 5-branch bit-decomposition ladder on every small packet.
    if (length <= 32u) [[likely]] {
        u8* const gp = s_gp; // RL-NX (Stage158): Keep gather-pipe base in register + inline 32B NEON burst store.
        u8* dst = g_gpCur;
        if (length) copySmall32(dst, bytes, length);
        u8* end = dst + length;
        if (end < gp + 32u) [[likely]] {
            g_gpCur = end;
            return;
        }
        s_stats.bytes += 32;
        // RL-NX (Stage152/158): Single-check linear halted-burst fast path with inline 32B NEON store.
        if (s_gpFast.remain >= 32u) [[likely]] {
#if defined(__aarch64__) || defined(RL_NX_PC_NEON)
            const uint8x16_t b0 = vld1q_u8(gp);
            const uint8x16_t b1 = vld1q_u8(gp + 16);
            vst1q_u8(s_gpFast.mem1, b0);
            vst1q_u8(s_gpFast.mem1 + 16, b1);
#else
            copy32xN(s_gpFast.mem1, gp, 32u);
#endif
            s_gpFast.mem1 += 32u;
            s_gpFast.wp += 32u;
            s_gpFast.remain -= 32u;
            s_piWp = s_gpFast.wp | s_gpFast.wrap;
            s_cpWp = s_gpFast.wp;
            b149(BHalted);
        } else {
            // RL-NX (Stage132/161c): Inline linked active GP FIFO burst32 fast path.
            // Guard MEM1 span BEFORE loading g_rlnxRawFast.cur or mutating wp/rp (drain nulls cur).
            const u32 wp = s_piWp & 0x03FFFFE0u;
            bool dualDone = false;
            if ((s_cpCr & (CR_LINK | CR_READ)) == (CR_LINK | CR_READ) && s_piEnd && s_cpEnd > s_cpBase &&
                (!(s_cpCr & CR_BP) || s_cpWp != s_cpBp) && s_cpRp == s_cpWp && s_cpWp == wp &&
                s_gpAsync && s_gpRaw && s_chunkSink && wp + 32u <= kGuestRamSize) {
                mem1SpanGuard(wp, 32u); // RL-NX (Stage161c)
                u8* cur = g_rlnxRawFast.cur;
                if (cur && cur + 32u <= g_rlnxRawFast.limit) {
                    u32 nwp = wp + 32u;
                    u32 wrap = s_piWp & 0x20000000u;
                    if (nwp >= s_piEnd + 32u) {
                        nwp = s_piBase;
                        wrap ^= 0x20000000u;
                    }
                    s_piWp = nwp | wrap;
                    u32 ncp = wp + 32u;
                    if (ncp >= s_cpEnd + 32u) ncp = s_cpBase;
                    s_cpWp = ncp;
                    s_cpRp = ncp;
#ifdef __SWITCH__
                    s136::add(s136::DualBytes,32);
#endif
                    copy32xN_dual(g_ram + wp, cur, s_gp, 32u);
                    g_rlnxRawFast.cur = cur + 32u;
                    g_rlnxRawFast.len += 32u;
                    g_rlnxRawFast.wrLocal += 32u;
                    dualDone = true;
                    // RL-NX (Stage134): headPtr store deferred to rawFastSync(); cpLagPushPos deferred to window-end / gxCpRead.
                }
            }
            if (!dualDone && !haltedBurst(wp)) {  // RL-NX (Stage150): halted at the breakpoint stays inline
                b149(BSmallMiss);  // RL-NX (Stage149)
                burst();
            }
        }
        const u32 rest = u32(end - (s_gp + 32u));
        if (rest) {
#if defined(__aarch64__) || defined(RL_NX_PC_NEON)
            const uint8x16_t t0 = vld1q_u8(s_gp + 32);
            const uint8x16_t t1 = vld1q_u8(s_gp + 48);
            vst1q_u8(s_gp, t0);
            vst1q_u8(s_gp + 16, t1);
#else
            memcpy(s_gp, s_gp + 32, rest);
#endif
        }
        g_gpCur = s_gp + rest;
        return;
    }
    // RL-NX (Stage100/127/130): stream aligned 32-byte bursts directly from caller when gather pipe is empty.
    if (gpLen() != 0) {
        const u32 count = 32u - gpLen();
        copySmall32(g_gpCur, bytes, count);
        bytes += count;
        g_gpCur = s_gp + 32u;
        length -= count;
        gxGatherBurst();
    }
    // RL-NX (Stage105/106/111): bulk contiguous copy + single raw FIFO push when linked active GP FIFO matches.
    // Allow CR_OVFINT/CR_UNFINT (distance is 0 before & after); push L1-hot `bytes` instead of reading back `dst`.
    gpFastInvalidate(); // RL-NX (Stage152): bulk loops advance s_piWp/s_cpWp directly.
    while (length >= 32 && (s_cpCr & (CR_LINK | CR_READ)) == (CR_LINK | CR_READ) &&
           s_piEnd && s_cpEnd == s_piEnd && s_cpBase == s_piBase && s_cpEnd > s_cpBase && s_gpAsync && s_gpRaw) {
        const u32 wp = s_piWp & 0x03FFFFE0u;
        if (s_cpRp != s_cpWp || s_cpWp != wp) break;
        if ((s_cpCr & CR_BP) && wp == s_cpBp) break;
        u32 stop = s_piEnd + 32u;
        if ((s_cpCr & CR_BP) && s_cpBp > wp && s_cpBp < stop) stop = s_cpBp;
        const u32 avail = stop - wp;
        const u32 run = std::min(length & ~31u, avail);
        if (run < 32) break;
        mem1SpanGuard(wp, run); // RL-NX (Stage161b)
#if defined(__SWITCH__)
        u8* dst = (wp + run <= kGuestRamSize) ? (g_ram + wp) : physPtr(wp, run);
#else
        u8* dst = physPtr(wp, run);
#endif
        if (!dst) break;
        u32 nwp = wp + run;
        u32 wrap = s_piWp & 0x20000000u;
        if (nwp >= s_piEnd + 32u) {
            nwp = s_piBase;
            wrap ^= 0x20000000u;
        }
        s_piWp = nwp | wrap;
        s_cpWp = nwp;
        s_cpRp = nwp;
        s_stats.bytes += run;
        // RL-NX (Stage124): Fused single-pass NEON dual-copy into MEM1 + raw ring eliminates libc memmove.
        u8* cur = g_rlnxRawFast.cur;
        if (s_chunkSink && cur && cur + run <= g_rlnxRawFast.limit) [[likely]] {
#ifdef __SWITCH__
            s136::add(s136::DualBytes,run);
#endif
            copy32xN_dual(dst, cur, bytes, run);
            g_rlnxRawFast.cur = cur + run;
            g_rlnxRawFast.len += run;
            g_rlnxRawFast.wrLocal += run;
            // RL-NX (Stage134): headPtr store deferred to rawFastSync(); cpLagPushPos deferred to window-end / gxCpRead.
        } else {
            copy32xN(dst, bytes, run);
            if (run == 32) pushRawLocal32(bytes, s_cpRp);
            else pushRawLocal(bytes, run, s_cpRp);
        }
        bytes += run;
        length -= run;
    }
    // RL-NX (Stage117): bulk MEM1 copy when halted at breakpoint (or CR_READ off) — avoids 32B burst32/cpRun loop.
    if (length >= 32 && (s_cpCr & CR_LINK) && s_piEnd && s_cpEnd == s_piEnd && s_cpBase == s_piBase &&
        s_cpEnd > s_cpBase && (!(s_cpCr & CR_READ) || (s_bpHit && (s_cpCr & CR_BP) && s_cpRp == s_cpBp))) {
        bool wrote = false;
        while (length >= 32) {
            const u32 wp = s_piWp & 0x03FFFFE0u;
            if (s_cpWp != wp) break;
            const u32 avail = (s_piEnd + 32u) - wp;
            const u32 run = std::min(length & ~31u, avail);
            if (run < 32) break;
            mem1SpanGuard(wp, run); // RL-NX (Stage160)
#if defined(__SWITCH__)
            u8* dst = (wp + run <= kGuestRamSize) ? (g_ram + wp) : physPtr(wp, run);
#else
            u8* dst = physPtr(wp, run);
#endif
            if (!dst) break;
            // RL-NX (Stage125): Inline NEON 32B-strided copy eliminates libc memmove (0.29 ms/f) on halted bulk FIFO writes.
            copy32xN(dst, bytes, run);
            u32 nwp = wp + run;
            u32 wrap = s_piWp & 0x20000000u;
            if (nwp >= s_piEnd + 32u) {
                nwp = s_piBase;
                wrap ^= 0x20000000u;
            }
            s_piWp = nwp | wrap;
            s_cpWp = nwp;
            s_stats.bytes += run;
            bytes += run;
            length -= run;
            wrote = true;
        }
        if (wrote) {
            if (s_cpCr & (CR_OVFINT | CR_UNFINT)) cpUpdateIrq();
            gpFastTryArm(s_piWp & 0x03FFFFE0u); // RL-NX (Stage160): re-arm GpFastWin after halted bulk copy
        }
    }
    // RL-NX (Stage135): bulk MEM1 copy for unlinked Display List recording (!(s_cpCr & CR_LINK)).
    // Replaces 36-112 per-32B burst32() calls per terrain strip with one NEON copy32xN, preserving MEM1 copy.
    if (length >= 32 && !(s_cpCr & CR_LINK) && s_piEnd && s_piEnd >= s_piBase) {
        while (length >= 32) {
            const u32 wp = s_piWp & 0x03FFFFE0u;
            if (wp > s_piEnd) break;
            const u32 avail = (s_piEnd + 32u) - wp;
            const u32 run = std::min(length & ~31u, avail);
            if (run < 32) break;
            mem1SpanGuard(wp, run); // RL-NX (Stage161b)
#if defined(__SWITCH__)
            u8* dst = (wp + run <= kGuestRamSize) ? (g_ram + wp) : physPtr(wp, run);
#else
            u8* dst = physPtr(wp, run);
#endif
            if (!dst) break;
            copy32xN(dst, bytes, run);
            u32 nwp = wp + run;
            u32 wrap = s_piWp & 0x20000000u;
            if (nwp >= s_piEnd + 32u) {
                nwp = s_piBase;
                wrap ^= 0x20000000u;
            }
            s_piWp = nwp | wrap;
            s_stats.bytes += run;
            bytes += run;
            length -= run;
        }
    }
    while (length >= 32) {
        s_stats.bytes += 32;
        b149(BLoop);  // RL-NX (Stage149)
        burst32(bytes);
        bytes += 32;
        length -= 32;
    }
    if (length) {
        // RL-NX (Stage126/130): Overlapping tail copy (< 32B) into gather pipe buffer.
        copySmall32(g_gpCur, bytes, length);
        g_gpCur += length;
    }
}

void gxFifoWrite(u32 v, int size) {
    // RL-NX: oracle test (PERF_PLAN 0b-ii) - a probe runs a function twice; letting either pass push bytes
    // into the gather pipe would submit its draws for real. Both engines see the same silent pipe instead.
    if (g_oracleIo) return;
    if (s_callerOn && size == 1 && ((v & 0xF8) == 0x80 || v == 0x40)) {  // RL-NX: R2_DRAW_CALLER
        // curFn was 0 for every draw in the first run (the GX writes happen on a fiber whose context has
        // no function recorded), so fall back to the return address and print the ring once to see which
        // it is.
        const rt::Ctx& c = rt::curCtx();
        s_callerCount[c.curFn ? c.curFn : c.lr]++;
        static bool once = false;
        if (!once) {
            once = true;
            logf("call", "draw command %02X on fiber: curFn %08X lr %08X, ring %s, %s", u8(v), c.curFn, c.lr,
                 traceRing(6).c_str(), guestBacktrace().c_str());
        }
    }
    u8* d = g_gpCur;  // big-endian into the pipe (s_gp has room past 32 bytes)
    if (size == 4) {
        const u32 b = __builtin_bswap32(v);
        memcpy(d, &b, 4);
    } else if (size == 2) {
        const u16 b = __builtin_bswap16(u16(v));
        memcpy(d, &b, 2);
    } else {
        *d = u8(v);
    }
    g_gpCur = d + size;
    if (gpLen() >= 32) gxGatherBurst();
}

// RL-NX (9.53): one full 32-byte burst (from gxFifoWrite or ctx.h's inline gpPut). s_stats.bytes is counted
// here, per burst, since the inline path no longer passes through gxFifoWrite.
void gxGatherBurst() {
    s_stats.bytes += 32;
    // RL-NX (Stage152): Single-check linear halted-burst fast path (99.7% of bursts; strictly preserves MEM1 copy).
    if (s_gpFast.remain >= 32u) [[likely]] {
        copy32xN(s_gpFast.mem1, s_gp, 32u);
        s_gpFast.mem1 += 32u;
        s_gpFast.wp += 32u;
        s_gpFast.remain -= 32u;
        s_piWp = s_gpFast.wp | s_gpFast.wrap;
        s_cpWp = s_gpFast.wp;
        b149(BHalted);
    } else {
        // RL-NX (Stage134/161c): Inline linked+active raw fast path directly in gxGatherBurst().
        // Guard MEM1 span BEFORE loading g_rlnxRawFast.cur or mutating wp/rp (drain nulls cur).
        const u32 wp = s_piWp & 0x03FFFFE0u;
        bool dualDone = false;
        if ((s_cpCr & (CR_LINK | CR_READ)) == (CR_LINK | CR_READ) && s_piEnd && s_cpEnd > s_cpBase &&
            (!(s_cpCr & CR_BP) || s_cpWp != s_cpBp) && s_cpRp == s_cpWp && s_cpWp == wp &&
            s_gpAsync && s_gpRaw && s_chunkSink && wp + 32u <= kGuestRamSize) {
            mem1SpanGuard(wp, 32u); // RL-NX (Stage161c)
            u8* cur = g_rlnxRawFast.cur;
            if (cur && cur + 32u <= g_rlnxRawFast.limit) {
                u32 nwp = wp + 32u;
                u32 wrap = s_piWp & 0x20000000u;
                if (nwp >= s_piEnd + 32u) {
                    nwp = s_piBase;
                    wrap ^= 0x20000000u;
                }
                s_piWp = nwp | wrap;
                u32 ncp = wp + 32u;
                if (ncp >= s_cpEnd + 32u) ncp = s_cpBase;
                s_cpWp = ncp;
                s_cpRp = ncp;
                copy32xN_dual(g_ram + wp, cur, s_gp, 32u);
                g_rlnxRawFast.cur = cur + 32u;
                g_rlnxRawFast.len += 32u;
                g_rlnxRawFast.wrLocal += 32u;
                dualDone = true;
            }
        }
        if (!dualDone && !haltedBurst(wp)) {  // RL-NX (Stage150): halted at the breakpoint stays inline
            b149(BGatherMiss);  // RL-NX (Stage149)
            burst();
        }
    }
    const u32 rest = gpLen() - 32;
    if (rest) {
        // RL-NX (Stage108): rest is always 1..7 bytes and s_gp is 64 bytes; fixed 8-byte copy avoids PLT memcpy call.
        u64 tail;
        memcpy(&tail, s_gp + 32, 8);
        memcpy(s_gp, &tail, 8);
    }
    gpSetLen(rest);
}

void gxGatherRefresh() {
    g_gpLimit = (g_oracleIo || s_callerOn) ? nullptr : s_gp + 32;
    g_gpLimitP = s_fastPipe ? g_gpLimit : nullptr;  // RL-NX (Stage 4)
}

// RL-NX (Stage 4): the - menu's FAST PIPE row (menu_switch.cpp), on the game thread like every pipe write
void gxSetFastPipe(bool on) {
    s_fastPipe = on;
    gxGatherRefresh();
}
bool gxFastPipe() { return s_fastPipe; }

void gxFlushGatherPipe() {
    if (gpLen()) {
        memset(s_gp + gpLen(), 0, 32 - gpLen());  // NOPs
        gpSetLen(0);
        s_stats.bytes += 32;  // RL-NX (9.53): counted per burst now
        burst();
    }
    gxGpKick();  // RL-NX (9.57): PPCSync follows GXFlush / GXSetDrawDone: the game is about to wait for the GP
}

// RL-NX: R2_DRAW_CALLER - the guest functions that wrote draw commands since the last call, most first
// (the window is whatever the caller chooses, e.g. 30 frames).
void gxDrawCallerLog(u64 frame) {
    if (!s_callerOn || s_callerCount.empty()) return;
    std::vector<std::pair<u32, u32>> v(s_callerCount.begin(), s_callerCount.end());
    std::sort(v.begin(), v.end(), [](const std::pair<u32, u32>& a, const std::pair<u32, u32>& b) {
        return a.second > b.second;
    });
    std::string line;
    for (size_t i = 0; i < v.size() && i < 5; i++) {
        char b[160];
        snprintf(b, sizeof b, "%s%s x%u", i ? ", " : "", describeAddr(v[i].first).c_str(), v[i].second);
        line += b;
    }
    logf("call", "draw commands up to frame %llu written by: %s", (unsigned long long)frame, line.c_str());
    s_callerCount.clear();
}

void gxResetGatherPipe() {
    static int n = 0;
    if (gpLen() && n++ < 16) {
        char b[100] = {};
        for (u32 i = 0; i < gpLen() && i < 32; i++) snprintf(b + 3 * i, 4, "%02X ", s_gp[i]);
        logf("gx", "gather pipe reset with %u bytes pending: %s", gpLen(), b);
    }
    gpSetLen(0);
}

// --- PI FIFO registers (0xCC00300C..0x14) ---------------------------------------------------
u32 gxPiRead(u32 off) {
    switch (off) {
    case 0x0C: return s_piBase;
    case 0x10: return s_piEnd;
    case 0x14: return s_piWp;
    default: return 0;
    }
}
bool fifoLog() {
    static const bool on = envFlag("R2_FIFO_LOG");
    return on;
}

// RL-NX (Stage172): GXEnableBreakPt turns GP reading off, moves the breakpoint and turns it on again, once a frame. Waiting
// for the in-flight pieces there cost about 7.5 ms a time. The wait is only needed before the FIFO is given up, so it is
// owed until any register other than the breakpoint, status or control is touched (GXSetGPFifo writes the base next),
// and forgiven when reading comes back on. Every command write into a piece still waits by itself (mem1SpanGuard).
static bool s_readOffOwed = false;
static u64 s_readOffKept = 0;  // waits avoided, for [pm-172]
static inline void payReadOff() {
    if (!s_readOffOwed) [[likely]] return;
    s_readOffOwed = false;
    mem1SpanDrain();
}
extern "C" void rlnxWait172(uint64_t* out) { for (int i = 0; i < 4; i++) { out[2 * i] = s_wait172[i][0]; out[2 * i + 1] = s_wait172[i][1]; } out[8] = s_readOffKept; } // RL-NX (Stage172)
void gxPiWrite(u32 off, u32 v) {
    payReadOff();  // RL-NX (Stage172)
    gpFastInvalidate(); // RL-NX (Stage152)
    // RL-NX (Stage161c): Do NOT mem1SpanDrain() on PI FIFO writes — Hoth reprograms PI base/end/wp every
    // frame for unlinked Display List recording (115 KB/f), which caused 2-4 ms/f cpread stalls in 4916.
    // All MEM1 FIFO writes are individually guarded by mem1SpanGuard(), and CP teardown drains on CR_READ off / CP_BASE/END/RP.
    if (fifoLog()) logf("fifo", "PI %02X = %08X (gp pending %u)", off, v, gpLen());
    switch (off) {
    case 0x0C: s_piBase = v & 0x03FFFFE0; break;
    // Battle of Hoth records display lists with base 0, end 0x04000000 (past all memory: no wrap)
    // and the write pointer at the list; masked to 26 bits that end read as 0, "no FIFO", and
    // every burst of the list was dropped. (Dolphin keeps all bits of these registers.)
    case 0x10: s_piEnd = v & 0x07FFFFE0; break;
    case 0x14: s_piWp = v & 0x23FFFFE0; break;
    case 0x18:  // FIFO reset: the write pointer goes back to the base
        if (v & 1) s_piWp = s_piBase;
        break;
    }
}

// --- CP registers (0xCC000000) ------------------------------------------------------------
u16 gxCpRead(u32 off) {
    off &= 0x7E;
    if (off != 0x02) payReadOff();  // RL-NX (Stage172)
    // RL-NX (Stage134b): Record latest deferred fast-window CP lag entry BEFORE gxGpKick() clears g_rlnxRawFast.cur.
    if (cpLagActive() && g_rlnxRawFast.cur) cpLagPushPos(s_cpRp, g_rlnxRawFast.wrLocal);
    // RL-NX (9.57): every answer below comes from the game thread's own pointers; the sync only kept the renderer
    // from reading memory late. With the GP thread on, that is left to the PE events (gpToken / gpFinish fence),
    // and a read only makes the queued bytes visible, in case the game spins here until something happens.
    if (s_gpAsync) {
        gxGpKick();
        // RL-NX (Stage 6): raw mode - the read pointer below is past lists only the worker has read; let it run them
        // before the game can conclude it may rewrite them (~6 CP reads a second in level, 13:54 [pm-mem] cp_rd)
        if (cpLagActive()) {
            gxGpPoll();  // RL-NX (Stage 11): CP LAG - no wait, the pointers below are the worker's progress
        } else if (s_gpRaw && s_gpDrainBridge) {
            s_gpDrainBridge();
            gxGpPoll();
        }
    } else if (s_syncHook) s_syncHook();
    const u32 rpSeen = cpLagActive() ? cpLagRp() : s_cpRp;  // RL-NX (Stage 11): the read pointer the game sees
    // RL-NX (Stage197): the read pointer itself (0x38/0x3A) and the distance read with it (0x30/0x32) never lag. The game
    // saves them before it switches to another FIFO and writes the pointer back later; a lagging one came back 32 bytes
    // early, that burst ran twice and the picture could freeze (Stage193: Slave I's targeting view). Stage193 waited for the
    // worker here, but the end of every frame reads the pointer too (80031628, for the write pointer), and that cost 1.4-5 ms
    // a frame. s_cpRp is the value the wait ended with. The memory stays safe: writing the FIFO's base or read pointer
    // waits (gxCpWrite), and "idle" in the status register still means the worker has read everything.
    switch (off) {
    case 0x00: {  // status: overflow, underflow, read idle, command idle, breakpoint
        // A GP halted at a breakpoint with commands still behind it is not idle: before moving
        // the GP FIFO the game spins on GXGetGPStatus until read+command idle, while its
        // interrupt callback releases the queued frames one breakpoint at a time. Reporting
        // idle at the breakpoint made it switch FIFOs with two frames (and their draw-dones)
        // still unread, so its frames-in-flight counter never drained.
        const bool readIdle = rpSeen == s_cpWp;  // RL-NX (Stage 11): rpSeen
        const bool cmdIdle = readIdle || !(s_cpCr & CR_READ);
        return u16((cpOverflow() ? 1 : 0) | (cpUnderflow() ? 2 : 0) | (readIdle ? 4 : 0) | (cmdIdle ? 8 : 0) |
                   (s_bpHit ? 0x10 : 0));
    }
    case 0x02: return s_cpCr;
    case 0x30: case 0x32: {  // read-write distance: what is still unread (behind a breakpoint)
        const u32 size = s_cpEnd + 32 - s_cpBase;
        const u32 d = s_cpWp >= s_cpRp ? s_cpWp - s_cpRp : s_cpWp + size - s_cpRp;  // RL-NX (Stage197): was rpSeen
        return off == 0x30 ? u16(d) : u16(d >> 16);
    }
    case 0x34: return u16(s_cpWp);
    case 0x36: return u16(s_cpWp >> 16);
    case 0x38: return u16(s_cpRp);  // RL-NX (Stage197): was rpSeen
    case 0x3A: return u16(s_cpRp >> 16);
    default: return s_cpReg[off / 2];
    }
}
void gxCpWrite(u32 off, u16 v) {
    gpFastInvalidate(); // RL-NX (Stage152)
    off &= 0x7E;
    if (fifoLog() && off >= 0x02) {
        logf("fifo", "CP %02X = %04X (rp %08X wp %08X pi wp %08X)", off, v, s_cpRp, s_cpWp, s_piWp);
        if (s_cmdLog >= 3 && (off == 0x02 || off == 0x20 || off == 0x3C)) logf("fifo", "  from %s", traceRing(10).c_str());
    }
    if (off != 0x02 && off != 0x3C && off != 0x3E) payReadOff();  // RL-NX (Stage172)
    s_cpReg[off / 2] = v;
    switch (off) {
    case 0x02: {
        const u16 old = s_cpCr;
        // RL-NX (Stage102B/161c): Drain in-flight zero-copy MEM1 spans ONLY when CR_READ turns off
        // (level exit / GP stop), NOT when CR_LINK toggles for per-frame Display List recording.
        // RL-NX (Stage172): owed rather than done; see payReadOff.
        if ((old & CR_READ) && !(v & CR_READ)) {
            if (s_mem1SpanCount && s_gpReadPos) mem1SpanPrune(s_gpReadPos());
            s_readOffOwed = s_mem1SpanCount != 0;
        } else if ((v & CR_READ) && s_readOffOwed) {
            s_readOffOwed = false;
            s_readOffKept++;
        }
        s_cpCr = v;
        if (s_log && (old ^ v)) logf("gx", "CP_CR %04X (read %d, link %d)", v, v & 1, (v >> 4) & 1);
        if (!(v & CR_BP)) s_bpHit = false;  // disabling the breakpoint releases the GP
        cpUpdateIrq();
        cpRun();
        break;
    }
    case 0x04:  // CP_CLEAR: the watermark flags are live; re-evaluate
        cpUpdateIrq();
        break;
    case 0x20: case 0x22:
        if (s_gpAsync && s_gpRaw) {
            flushRawLocal();
            if (s_gpDrainBridge) { Wait172 w(3); s_gpDrainBridge(); gxGpPoll(); }
            cpLagClear();
        }
        s_cpBase = regPair(0x20, 0x22) & 0x03FFFFE0; if (off == 0x20) s_gpFifoSets++; break;
    case 0x24: case 0x26:
        if (s_gpAsync && s_gpRaw) {
            flushRawLocal();
            if (s_gpDrainBridge) { Wait172 w(3); s_gpDrainBridge(); gxGpPoll(); }
            cpLagClear();
        }
        s_cpEnd = regPair(0x24, 0x26) & 0x03FFFFE0; break;
    case 0x28: case 0x2A: s_cpHi = regPair(0x28, 0x2A); break;
    case 0x2C: case 0x2E: s_cpLo = regPair(0x2C, 0x2E); break;
    case 0x30: case 0x32: break;  // read-write distance: derived from the pointers
    case 0x34: case 0x36:
        s_cpWp = regPair(0x34, 0x36) & 0x03FFFFE0;
        if (off == 0x36) cpRun();
        break;
    case 0x38: case 0x3A:
        flushDecodedLocal(); // RL-NX (Stage100)
        if (s_gpAsync && s_gpRaw) {
            flushRawLocal();
            if (s_gpDrainBridge) { Wait172 w(3); s_gpDrainBridge(); gxGpPoll(); }
        }
        s_cpRp = regPair(0x38, 0x3A) & 0x03FFFFE0;
        cpLagClear();  // RL-NX (Stage 11): a new read pointer; earlier chunks no longer say where the GP is
        if (s_gpAsync && s_gpRaw) s_chunkSink(nullptr, 0);  // RL-NX (Stage 6): the worker drops its partial command
        else if (s_gpAsync) { s_walkCmd.clear(); s_walkHead = 0; }  // RL-NX (9.57): the walker holds the partial command
        else s_cmd.clear();
        break;
    case 0x3C: case 0x3E:
        s_cpBp = regPair(0x3C, 0x3E) & 0x03FFFFE0;
        if (s_bpHit && s_cpRp != s_cpBp) {  // moved: the GP may go on
            s_bpHit = false;
            cpUpdateIrq();
        }
        if (off == 0x3E) cpRun();
        break;
    }
}

}  // namespace rt

// --- save states ----------------------------------------------------------------------------
#include "../savestate.h"
namespace rt {
void gxFifoSaveState(state::Writer& w) {
    // RL-NX (9.57): s_cmd and the VCD/VAT state are the GP thread's while it runs
    flushDecodedLocal(); // RL-NX (Stage100)
    flushRawLocal();     // RL-NX (Stage102)
    walkCmdCompact();
    if (s_gpAsync && s_gpDrainAll) s_gpDrainAll();
    gxGpPoll();
    const bool walk = s_gpAsync && !s_gpRaw;  // the walker holds the partial command: save it where the old layout has it (RL-NX Stage 6: not in raw mode)
    if (walk) s_cmd.swap(s_walkCmd);
    w.section("GXFF");
    w.pod(s_piBase);
    w.pod(s_piEnd);
    w.pod(s_piWp);
    w.pod(s_cpReg);
    w.pod(s_cpBase);
    w.pod(s_cpEnd);
    w.pod(s_cpWp);
    w.pod(s_cpRp);
    w.pod(s_cpHi);
    w.pod(s_cpLo);
    w.pod(s_cpBp);
    w.pod(s_cpCr);
    w.vec(s_cmd);
    w.pod(s_vtx.vcdLo);  // RL-NX (9.57): the vertex state is a struct now (same bytes)
    w.pod(s_vtx.vcdHi);
    w.pod(s_vtx.vatA);
    w.pod(s_vtx.vatB);
    w.pod(s_vtx.vatC);
    w.pod(s_bpHit);
    w.pod(s_gp);
    {
        const u32 len = gpLen();  // RL-NX (9.53): the fill level is a pointer now
        w.pod(len);
    }
    w.pod(s_gpFifoSets);
    if (walk) s_cmd.swap(s_walkCmd);  // RL-NX (9.57)
}

void gxFifoLoadState(state::Reader& r) {
    gpFastInvalidate(); // RL-NX (Stage152)
    flushDecodedLocal(); // RL-NX (Stage100)
    flushRawLocal();     // RL-NX (Stage102)
    s_walkHead = 0;
    if (s_gpAsync && s_gpDrainAll) s_gpDrainAll();  // RL-NX (9.57): as gxFifoSaveState
    gxGpPoll();
    r.section("GXFF");
    r.pod(s_piBase);
    r.pod(s_piEnd);
    r.pod(s_piWp);
    r.pod(s_cpReg);
    r.pod(s_cpBase);
    r.pod(s_cpEnd);
    r.pod(s_cpWp);
    r.pod(s_cpRp);
    r.pod(s_cpHi);
    r.pod(s_cpLo);
    r.pod(s_cpBp);
    r.pod(s_cpCr);
    r.vec(s_cmd);
    r.pod(s_vtx.vcdLo);  // RL-NX (9.57): the vertex state is a struct now (same bytes)
    r.pod(s_vtx.vcdHi);
    r.pod(s_vtx.vatA);
    r.pod(s_vtx.vatB);
    r.pod(s_vtx.vatC);
    s_vtx.vsOk = 0;  // RL-NX (Stage 5): the cached vertex sizes belong to the old registers
    r.pod(s_bpHit);
    r.pod(s_gp);
    {
        u32 len = 0;  // RL-NX (9.53)
        r.pod(len);
        gpSetLen(len < 32 ? len : 0);
    }
    r.pod(s_gpFifoSets);
    if (s_gpAsync && !s_gpRaw) {  // RL-NX (9.57): the walker splits from here on (RL-NX Stage 6: the worker does in raw mode)
        s_walkCmd.swap(s_cmd);
        s_cmd.clear();
        s_vtxWalk = s_vtx;
    }
    cpUpdateIrq();
}
}  // namespace rt
