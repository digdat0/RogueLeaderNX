// RL-NX (Stage136): switches shared between runtime, Aurora and deko.
// Keep recording IDs local to the current frame. Counters are opt-in.
#pragma once
#include <atomic>
#include <cstdint>
namespace s136 {
enum Flag { Detail, Split, Queue, FastQueue, EventWake, RenderCore2, Pack, Stage138, FlagCount };
enum Metric { FifoBytes, DualBytes, Requested, Sent, Resend, Scans, Cached,
              SplitCalls, TailHits, RangeHits, MatrixWritten, MaterialWritten, Avoided, Checked, Mismatches,
              Vert, Idx, Ubo, Storage, Upload, MatrixOnly, UniformKeys, UniformCalls, UniformSame,
              BridgeBytes, RenderWait, RenderBusy, DirectBytes, Count };
extern std::atomic<bool> flags[FlagCount];
extern std::atomic<uint64_t> counters[Count];
inline bool on(Flag f) { return flags[f].load(std::memory_order_relaxed); }
// Stage 138. Each event has a single writer. Publish in batches to keep
// atomic read/modify/write and cache-line contention off the draw path.
enum Event138 { Grid, GridFallback, Cull, Objects, Mesh, Rebased, Prefix, ArrayHit, TexSkip, Packet, GridHit, GridMiss,
    // RL-NX (Stage139): independent producer, splitter and FIFO events.
    Emit4, Emit6, Emit10, Emit18, DirectGrid, StrideReject, SplitStrip, SingleStrip,
    StateReject, LayoutReject, Runs, Batched, Bulk, Replay, Tile, FusedDraw, FusedGrid, FusedMesh, ChainTiles, PackedDraw, PackedGrid, PackedBlocks, StripX, StripZ, Blended, ShadowFast, ShadowScalar, BpSpace, Halted, Unlinked, Events138 };
struct alignas(64) Total138 {
    uint64_t local = 0, batch = 0;
    std::atomic<uint64_t> published{0};
};
inline Total138 totals138[Events138];
inline void note138(Event138 id, uint64_t value=1) {
    auto& s=totals138[id];
    s.local+=value;
    if ((++s.batch & 31)==0) s.published.store(s.local,std::memory_order_relaxed);
}
inline void add(Metric m, uint64_t n=1) {
    if (on(Detail)) counters[m].fetch_add(n,std::memory_order_relaxed);
}
// 136D is independent of the expensive per-draw Detail flag.
enum QueueMetric { Pushes, PushTicks, SlowPush, Full, FullTicks, Pops, PopTicks, Empty, EmptyTicks,
                   Depth, MaxDepth, PeakPush, PeakPop, BeginTicks, EncodeTicks, EndTicks,
                   FastPush, Fallback, Immediate, Contended, ContendedTicks, PushHold, PopHold,
                   PopImmediate, PopContended, PopContendedTicks, PushCpu, PushOffCpu, CpuSamples,
                   ParkCount, ParkTicks, Timeouts, WakeLag, WakeSamples, PeakLag, Signals,
                   Render0, Render1, Render2, QueueCount };
extern std::atomic<uint64_t> queueStats[QueueCount];
inline void queueAdd(QueueMetric k, uint64_t n=1) {
    queueStats[k].fetch_add(n,std::memory_order_relaxed);
}
inline void queueMax(QueueMetric k, uint64_t n) {
    auto& peak=queueStats[k];
    auto old=peak.load(std::memory_order_relaxed);
    while (old<n && !peak.compare_exchange_weak(old,n,std::memory_order_relaxed)) {}
}
// 136D2: Horizon operations live in the Switch runtime, outside Aurora.
void applyRenderCore();
bool fifoProducer();
uint64_t cpuTicks();
void initWake();
void armWorker();
void cancelArm();
void notifyWorker();
void waitWorker(uint64_t timeoutNs);
unsigned currentCore();
enum Point { RecordOpen, RecordEnd, RenderBegin, SubmitBegin, SubmitEnd, GameEnd, BridgeEnd, Points };
void mark(uint64_t id, Point p);
void boundary(Point p);
void fifoKick();
uint64_t tick();
void sample(unsigned role);
}
