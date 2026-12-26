// RL-NX (Stage136): optional hardware experiments.
#ifdef __SWITCH__
#include "../deko/stage136.h"
#include "../deko/stage145.h"
extern "C" uint64_t rlReplayProgress145();
extern "C" int rlnxDocked(void);  // RL-NX (Stage192): switch/deko/device.cpp
#include <algorithm>
#endif
// RL-NX: the PERF LOG reporter (PERF_HANDOFF 10.x, "Step 1: log everything"). Switched from the - menu's
// PERF LOG row (on by default; boot.cfg R2_PERFLOG=0 starts it off).
//
// Every game frame (prof_switch.cpp rlProfMark calls rlPmFrame with the frame's game and present times)
// it adds the frame to a one-second window. A frame over kHitchNs gets its own "[hitch]" line with what
// that one frame spent (counter deltas since the previous frame), so slow frames are not averaged away.
// Each second it writes five lines, all key=value so switch/tools/perf_report.py can read them:
//
//   [pm]     frame rate, game / present time (avg/max ms), frame-time histogram, the game thread's timed
//            spans per frame (idle, HLE DSP, disc, audio submits, locked cache DMA), level, dock mode,
//            and this reporter's own cost
//   [pm-mem] guest memory accesses that left the inline arena path, per frame: IO writes and reads by
//            register block (gather pipe, CP, PE, VI, PI, DSP, DI/SI/EXI/AI), EFB peeks/pokes, the VM
//            region, the locked cache, anything else; quantized paired-single loads/stores
//   [pm-gx]  draws, Aurora's draws/merges, draws skipped or drawn with the ubershader while pipelines
//            build, pipelines queued/created, texture re-sends and upload KiB, vertex array KiB, EFB copies
//   [pm-dk]  deko3d per present: frame fence wait, acquire, recording, submit; submits per present,
//            GPU burst waits, uam shader compiles (count, ms) and how many are waiting
//   [pm-thr] CPU busy % of each thread the port placed (game, Aurora FIFO, render worker, audio, the
//            pipeline workers), from the kernel's per-thread tick count
//
// Everything is read from plain counters (src/runtime/perfmon.h); nothing here takes a lock the game
// thread could wait on, and the lines go through the async log writer.
#include <switch.h>
#if defined(RL_NX_PCTEST) // RL-NX (Stage173): libnx puts these in the global namespace
using u64 = uint64_t; using s32 = int32_t; using u32 = uint32_t;
#endif

#include <atomic>
#include <chrono>  // RL-NX (Stage 13): the reporter thread
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <new>     // RL-NX (Stage 13)
#include <thread>  // RL-NX (Stage 13)

#include "perfmon.h"
#include "native_terrain.h" // RL-NX: Stage 30 native success/fallback counters.
#include "terrain_timing.h" // RL-NX: plain C-compatible snapshot, no ctx header.
#include "native_jobs.h" // RL-NX: array work and caller wait.
#include "tex_jobs.h"  // RL-NX:
#include "gfx/bridge_timing.h"  // RL-NX:

extern "C" void pc_log_line(const char* fmt, ...);
// RL-NX (Stage136A): opt-in counters and a bounded ring keyed by Aurora frame ID.
// Worker threads only publish stamps. Formatting stays on the PERF LOG reporter.
extern "C" void rl136heap(int enabled, uint64_t* v);
namespace rt::gfx { bool menuOpen(); }
static std::atomic<unsigned> phase136{};
extern "C" void rl136phase(unsigned phase) {phase136.store(phase,std::memory_order_relaxed);}
namespace s136 {
std::atomic<uint64_t> queueStats[QueueCount]{};
// 136D2: one auto-clear event for the single render worker. The worker
// announces sleep before rechecking the ring. An early signal stays latched.
static UEvent renderEvent{};
static std::atomic<bool> sleeping{};
static std::atomic<uint64_t> signalled{};
void initWake() {
    sleeping.store(false);
    signalled.store(0);
    ueventCreate(&renderEvent,true);
}
void armWorker() {
    sleeping.store(true,std::memory_order_seq_cst);
}
void cancelArm() {
    sleeping.store(false,std::memory_order_seq_cst);
}
void notifyWorker() {
    if (!sleeping.exchange(false,std::memory_order_seq_cst)) return;
    if (on(Queue)) {
        signalled.store(tick(),std::memory_order_release);
        queueAdd(Signals);
    }
    ueventSignal(&renderEvent);
}
void waitWorker(uint64_t timeoutNs) {
    const auto start=on(Queue) ? tick() : 0;
    const auto rc=waitSingle(waiterForUEvent(&renderEvent),timeoutNs);
    const auto end=start ? tick() : 0;
    cancelArm();
    const auto stamp=signalled.exchange(0,std::memory_order_acq_rel);
    if (!start) return;
    queueAdd(ParkCount);
    queueAdd(ParkTicks,end-start);
    if (R_FAILED(rc)) queueAdd(Timeouts);
    else if (stamp && stamp<=end && stamp>=start) {
        queueAdd(WakeSamples);
        queueAdd(WakeLag,end-stamp);
        queueMax(PeakLag,end-stamp);
    }
}
unsigned currentCore() { return svcGetCurrentProcessorNumber(); }
uint64_t cpuTicks() {
    u64 t=0;
    const auto h=threadGetCurHandle();
    if (R_FAILED(svcGetInfo(&t,InfoType_ThreadTickCount,h,u64(-1))) &&
        R_FAILED(svcGetInfo(&t,InfoType_ThreadTickCountDeprecated,h,u64(-1)))) return 0;
    return t;
}
static void reportQueue(double t, double frames) {
    static bool ready = false;
    const bool enabled = on(Queue);
    uint64_t q[QueueCount];
    for (unsigned i=0; i<QueueCount; ++i) q[i]=queueStats[i].exchange(0,std::memory_order_relaxed);
    const bool emit = enabled && ready;
    ready = enabled;
    if (!emit) return;
    auto ms = [&](QueueMetric k) { return armTicksToNs(q[k])/1e6/frames; };
    pc_log_line("[pm-queue] t=%.1f push=%.3f push_ms=%.5f slow10=%.3f begin_ms=%.5f encode_ms=%.5f end_ms=%.5f full=%.3f full_ms=%.5f pop_lock=%.3f pop_ms=%.5f empty=%.3f empty_ms=%.5f depth_sum=%.3f max_depth=%llu max_push_us=%.2f max_pop_us=%.2f",
        t,q[Pushes]/frames,ms(PushTicks),q[SlowPush]/frames,ms(BeginTicks),ms(EncodeTicks),ms(EndTicks),
        q[Full]/frames,ms(FullTicks),q[Pops]/frames,ms(PopTicks),q[Empty]/frames,ms(EmptyTicks),q[Depth]/frames,
        (unsigned long long)q[MaxDepth],armTicksToNs(q[PeakPush])/1e3,armTicksToNs(q[PeakPop])/1e3);
    pc_log_line("[pm-lock] t=%.1f fast=%.4f fallback=%.4f immediate=%.4f contended=%.4f contended_ms=%.5f push_hold_ms=%.5f pop_hold_ms=%.5f pop_immediate=%.4f pop_contended=%.4f pop_contended_ms=%.5f cpu_samples=%.4f push_cpu_ms=%.5f push_offcpu_ms=%.5f",
        t,q[FastPush]/frames,q[Fallback]/frames,q[Immediate]/frames,q[Contended]/frames,ms(ContendedTicks),
        ms(PushHold),ms(PopHold),q[PopImmediate]/frames,q[PopContended]/frames,ms(PopContendedTicks),
        q[CpuSamples]/frames,ms(PushCpu),ms(PushOffCpu));
    pc_log_line("[pm-wake] t=%.1f parks=%.4f park_ms=%.5f timeouts=%.4f signals=%.4f samples=%.4f lag_ms=%.5f max_lag_us=%.2f render_c0=%.4f render_c1=%.4f render_c2=%.4f",
        t,q[ParkCount]/frames,ms(ParkTicks),q[Timeouts]/frames,q[Signals]/frames,q[WakeSamples]/frames,
        ms(WakeLag),armTicksToNs(q[PeakLag])/1e3,q[Render0]/frames,q[Render1]/frames,q[Render2]/frames);
}
static unsigned phaseMask=0;
static const char* label(unsigned mask) {
    switch(mask) {
    case 1:return "transition";
    case 2:return "action";
    case 4:return "menu";
    case 8:return "pause";
    case 16:return "cinematic";
    case 32:return "panel";
    default:return "mixed";
    }
}
std::atomic<bool> flags[FlagCount]{};
std::atomic<uint64_t> counters[Count]{};
static std::atomic<uint64_t> cores[4][4]{};
static std::atomic<uint64_t> activeId{}, lastDone{}, lastFlush{};
static std::atomic<uint64_t> handoffId{};
void fifoKick() {
    sample(0);
    lastFlush.store(armGetSystemTick(),std::memory_order_relaxed);
}
struct Trace {
    std::atomic<uint64_t> id{}, stamp[Points]{};
};
static Trace trace[256]{};
uint64_t tick() { return armGetSystemTick(); }
void sample(unsigned role) {
    const auto core=svcGetCurrentProcessorNumber();
    if (core<4) cores[role][core].fetch_add(1,std::memory_order_relaxed);
}
void mark(uint64_t id, Point p) {
    if (p==RecordOpen) activeId.store(id+1,std::memory_order_release);
    if (!on(Detail)) return;
    auto& r=trace[id%256];
    if (p==RecordOpen) {
        r.id.store(0,std::memory_order_release);
        for (auto& t:r.stamp) t.store(0,std::memory_order_relaxed);
        r.id.store(id+1,std::memory_order_release);
    }
    if (r.id.load(std::memory_order_acquire)!=id+1) return;
    r.stamp[p].store(tick(),std::memory_order_release);
    if (p==RecordEnd) sample(1);
    if (p==SubmitEnd) { sample(3); lastDone.store(id+1,std::memory_order_release); }
}
void boundary(Point p) {
    if (!on(Detail)) return;

    auto seq=activeId.load(std::memory_order_acquire);
    if (seq) {
        mark(seq-1,p);
        if(p==GameEnd) handoffId.store(seq-1,std::memory_order_release);
    }
}
static void timelines() {
    static uint64_t next=0;
    const auto end=lastDone.load(std::memory_order_acquire);
    if(end>next+256) { pc_log_line("[pm-136] timeline overrun=%llu",(unsigned long long)(end-next-256)); next=end-256; }
    for (; next<end; ++next) {
        auto& r=trace[next%256];
        if(r.id.load(std::memory_order_acquire)!=next+1) continue;
        unsigned long long u[Points];
        for(unsigned j=0;j<Points;++j) u[j]=armTicksToNs(r.stamp[j].load(std::memory_order_acquire))/1000;
        if(!u[SubmitEnd] || r.id.load(std::memory_order_acquire)!=next+1) continue;
        pc_log_line("[pm-path] id=%llu open=%llu handoff=%llu bridge_last=%llu fifo_end=%llu render_begin=%llu submit=%llu done=%llu",
          (unsigned long long)next,u[RecordOpen],u[GameEnd],u[BridgeEnd],u[RecordEnd],u[RenderBegin],u[SubmitBegin],u[SubmitEnd]);
    }
}
static void report(double t,double f) {
    static uint64_t before[4]{};
    uint64_t heap[4];
    const bool show=on(Detail);
    rl136heap(show,heap);
    double h[4];
    for(unsigned i=0;i<4;++i) {h[i]=(heap[i]-before[i])/f; before[i]=heap[i];}
    static bool ready=false;
    pc_log_line("[pm-phase] t=%.1f phase=%s", t,label(phaseMask));
    phaseMask=0;
    reportQueue(t,f);
    if(!show) {ready=false;return;}
    double v[Count];
    for(unsigned i=0;i<Count;++i) v[i]=counters[i].exchange(0,std::memory_order_relaxed)/f;
    if(!ready) { ready=true; for(auto& row:cores) for(auto& x:row) x.exchange(0); return; }
    pc_log_line("[pm-copy] t=%.1f append=%.1f dual=%.1f bridge_ring=%.1f requested=%.1f sent=%.1f resend=%.2f vert=%.1f index=%.1f uniform=%.1f storage=%.1f texture=%.1f",
        t,v[FifoBytes],v[DualBytes],v[BridgeBytes],v[Requested],v[Sent],v[Resend],v[Vert],v[Idx],v[Ubo],v[Storage],v[Upload]);
    pc_log_line("[pm-pack] t=%.1f enabled=%d direct_bytes=%.1f",t,int(on(Pack)),v[DirectBytes]);
    pc_log_line("[pm-state] t=%.1f scans=%.2f dl_hits=%.2f",t,v[Scans],v[Cached]);
    pc_log_line("[pm-split] t=%.1f calls=%.2f tail_hits=%.2f ranges=%.2f matrix_bytes=%.1f material_bytes=%.1f avoided_bytes=%.1f checked=%.3f mismatches=%.4f",
        t,v[SplitCalls],v[TailHits],v[RangeHits],v[MatrixWritten],v[MaterialWritten],v[Avoided],v[Checked],v[Mismatches]);
    pc_log_line("[pm-ubo] t=%.1f draws=%.2f reused=%.2f keys=%.2f matrix_only=%.2f",
        t,v[UniformCalls],v[UniformSame],v[UniformKeys],v[MatrixOnly]);
    pc_log_line("[pm-136] t=%.1f alloc=%.2f free=%.2f sampled_free=%.3f cross=%.3f render_full_ms=%.4f render_work_ms=%.4f",
        t,h[0],h[1],h[2],h[3],armTicksToNs(uint64_t(v[RenderWait]))/1e6,armTicksToNs(uint64_t(v[RenderBusy]))/1e6);
    const char* roles[]={"game","fifo","bridge","render"};
    for(unsigned i=0;i<4;++i) {
        unsigned n[4];
        for(unsigned j=0;j<4;++j) n[j]=unsigned(cores[i][j].exchange(0,std::memory_order_relaxed));
        pc_log_line("[pm-core] t=%.1f role=%s c0=%u c1=%u c2=%u c3=%u",t,roles[i],n[0],n[1],n[2],n[3]);
    }
}
}

extern "C" int rlnx_perf_threads(Handle* handles, const char** names, int max);  // perf_switch.cpp
extern "C" void rlnx_dk_totals(RlPmDkTotals* out);                               // deko/device.cpp

// The headless build has no deko3d layer: its totals read 0.
extern "C" __attribute__((weak)) void rlnx_dk_totals(RlPmDkTotals* out) { std::memset(out, 0, sizeof *out); }
extern "C" void melee_nx_perf_background_thread(const char* name);  // RL-NX (Stage 13): perf_switch.cpp

// RL-NX: Read counters without taking the FIFO/renderer locks.
// RL-NX: Cumulative FIFO counters; no FIFO locks in the reporter.
// RL-NX: Stage 38 cumulative execution evidence, never hold renderer/input locks in the reporter.
extern "C" int rlnxInputOwnerOn(); extern "C" void rlnxInputOwnerTotals(uint64_t*,uint64_t*);
extern "C" int rlnxNativeSceneActive(); extern "C" void rlnxNativeSceneTotals(uint64_t*); // RL-NX (Stage87): native scene telemetry.
extern "C" int rlnxGxMeshesOn(); extern "C" void rlnxGxMeshesTotals(uint64_t*); // RL-NX: Stage75 actual mesh coverage.
extern "C" int rlnxGxScheduledActive(); extern "C" void rlnxGxScheduleTotals(uint64_t*); // RL-NX: Stage73.
extern "C" int rlnxGxDecodedOn(); extern "C" int rlnxGxTranslatorActive(); extern "C" void rlnxGxTranslatorTotals(uint64_t*); // RL-NX: Stage71 invariants and completed semantic operations.
extern "C" int rlnxGxPreparedOn(); extern "C" void rlnxGxPreparedTotals(uint64_t*); // RL-NX: Stage69.
extern "C" void rlnxGxDecodedTotals(uint64_t*); // RL-NX: Stage 67.
extern "C" int rlnxFifoLightBlockOn(); extern "C" void rlnxFifoLightBlockTotals(uint64_t*,uint64_t*); // RL-NX: Stage 64.
extern "C" int rlnxLightCacheOn(); extern "C" void rlnxLightCacheTotals(uint64_t*,uint64_t*);
extern "C" int rlnxIndexPatternsOn();
extern "C" void rlnxIndexPatternsTotals(uint64_t*,uint64_t*,uint64_t*,uint64_t*);
// RL-NX (Stage147): cumulative copy-texture binding invalidations kept and skipped (texture.cpp).
namespace aurora::gx::texture { void copy_invalidation_counts(uint64_t& invalidated, uint64_t& skipped) noexcept; }
extern "C" void rlnxMatrixPoolTotals(uint64_t* out); // RL-NX (Stage148): shader_info.cpp
extern "C" void rlnxBurstTotals(uint64_t* out); // RL-NX (Stage149): gx_fifo.cpp burst-path totals
extern "C" void rlnxPieceTotals(uint64_t* out); // RL-NX (Stage186): command_processor.cpp
extern "C" void rlnxTileTotals(uint64_t* out); // RL-NX (Stage173): command_processor.cpp
extern "C" void rlnxGrowingTotals(uint64_t* out);
extern "C" void rlnxTerrainJobTotals(uint64_t* out); // RL-NX (Stage173)
extern "C" void rlnxTerrainDropped(uint64_t* out); // RL-NX (Stage175): hle_terrain_build.cpp
extern "C" void rlnxMeshReuseTotals(uint64_t* out);  // RL-NX (Stage148): command_processor.cpp
extern "C" void rlnxWait172(uint64_t* out);          // RL-NX (Stage172): gx_fifo.cpp
extern "C" void rlnxCopies172(uint64_t* out);        // RL-NX (Stage172): recording.cpp
extern "C" void rlnxTables172(uint64_t* out);        // RL-NX (Stage172): command_processor.cpp
extern "C" void rlnxMtxBatchTotals(uint64_t* out);   // RL-NX (Stage156c): command_processor.cpp
extern "C" void rlnxTotals168(uint64_t* out);   // RL-NX (Stage168): command_processor.cpp
extern "C" void rlnxTotals189(uint64_t* out);   // RL-NX (Stage189): command_processor.cpp
extern "C" uint64_t rlnxTileRebased(); // RL-NX (Stage175): command_processor.cpp
extern "C" void rlnxTotals175(uint64_t* out);   // RL-NX (Stage175): command_processor.cpp
// RL-NX (Stage150): decline reasons of the GXBegin and SegmentBounds natives (hle_hot_ranks/hle_hot_collision).
namespace rt { extern "C" void rlnxBeginCleanWhy(uint64_t* out); extern "C" void rlnxSegmentBoundsWhy(uint64_t* out);
extern "C" void rlnxTerrainWalkTotals(uint64_t* out); }  // RL-NX (Stage150): native HeightTerrainWalk calls/fallbacks
extern "C" int rlnxUniformDirectOn();
extern "C" void rlnxUniformDirectTotals(uint64_t*, uint64_t*, uint64_t*);
namespace {
uint64_t g_nativeTerrainStart[2]{}; // RL-NX:
uint64_t g_indexStart[4]{}; // RL-NX:
RlTerrainTotals g_terrainStart{}; // RL-NX:
uint64_t g_uniformCallsStart=0, g_uniformBytesStart=0, g_uniformFallbacksStart=0; // RL-NX:

constexpr uint64_t kWindowNs = 1000000000ull;  // one [pm] set per second
constexpr uint64_t kHitchNs = 50000000ull;     // a frame over 50 ms (3 vsyncs) gets a [hitch] line
constexpr int kHitchLinesPerWindow = 6;        // more are counted, not printed
constexpr int kThreads = 20; // RL-NX: include the new array helpers and all existing reporters.

std::atomic<bool> g_on{true};
std::atomic<bool> g_resetWant{false};  // RL-NX (Stage 13): rlPmSetEnabled -> the reporter thread: start a fresh window
bool g_envRead = false;

// Window state (game thread only).
RlPmCounters g_winStart, g_prevFrame;
RlPmDkTotals g_dkStart, g_dkPrevFrame;
uint64_t g_winStartNs = 0, g_frames = 0, g_gameSum = 0, g_gameMax = 0, g_presentSum = 0, g_presentMax = 0;
// Reporter thread only. Nearest-rank quantiles, independent of the optional profiler.
struct Window138 {
    unsigned tape=0,firstPoll=0,lastPoll=0;
    void replay(uint64_t progress) {
        const unsigned id=unsigned(progress>>32);
        if (!count) { tape=id; firstPoll=unsigned(progress); }
        if (id!=tape) tape=0;
        lastPoll=unsigned(progress);
    }
    void workload(double t) {
        using namespace s145;
        unsigned long long x[Count];
        for (unsigned i=0;i<Count;++i)
            x[i]=totals[i].exchange(0,std::memory_order_relaxed);
        pc_log_line("[pm-145] t=%.1f draws=%llu arrays=%llu pipeline=%llu textures=%llu uniform=%llu command=%llu chains=%llu chain_ticks=%llu grids=%llu grid_ticks=%llu tape=%u first=%u last=%u",
            t,x[Draws],x[Arrays],x[Pipeline],x[Textures],x[Uniform],x[Command],
            x[Tiles],x[TileTicks],x[Grids],x[GridTicks],tape,tape?firstPoll:0,tape?lastPoll:0);
        pc_log_line("[pm-geo] t=%.1f packets=%llu verts=%llu indices=%llu storage=%llu ubo=%llu reused=%llu sent=%llu candidate=%llu grid_v=%llu grid_i=%llu",
            t,x[Frames],x[Vert],x[Index],x[Storage],x[Ubo],x[Reused],x[Sent],x[Candidate],x[GridVert],x[GridIndex]);
        // RL-NX (Stage147): cumulative totals; difference consecutive lines for a window.
        uint64_t copyInvalidated=0, copySkipped=0;
        aurora::gx::texture::copy_invalidation_counts(copyInvalidated,copySkipped);
        pc_log_line("[pm-147] t=%.1f copy_invalidations_total=%llu copy_skips_total=%llu",
            t,(unsigned long long)copyInvalidated,(unsigned long long)copySkipped);
        // RL-NX (Stage148): cumulative matrix pool and mesh reuse totals; difference consecutive lines.
        uint64_t pool[4]{}, reuse[3]{};
        rlnxMatrixPoolTotals(pool);
        rlnxMeshReuseTotals(reuse);
        pc_log_line("[pm-148] t=%.1f pool=%llu pool_appends_total=%llu pool_bytes_total=%llu pool_tables_total=%llu mesh_reuse_total=%llu mesh_copies_total=%llu mesh_reuse_bytes_total=%llu",
            t,(unsigned long long)pool[3],(unsigned long long)pool[0],(unsigned long long)pool[1],(unsigned long long)pool[2],
            (unsigned long long)reuse[0],(unsigned long long)reuse[1],(unsigned long long)reuse[2]);
        uint64_t w172[9]{}, t172[2]{}, c172[6]{}; // RL-NX (Stage172): cumulative; waits (n, ticks at 19.2 MHz) by reason, table faults
        rlnxWait172(w172); rlnxTables172(t172); rlnxCopies172(c172);
        pc_log_line("[pm-172] t=%.1f full=%llu/%llu readoff=%llu/%llu overlap=%llu/%llu regs=%llu/%llu kept=%llu table_size=%llu table_merge=%llu old_copy=%llu/%llu/%llu new_copy=%llu/%llu/%llu",
            t,(unsigned long long)w172[0],(unsigned long long)w172[1],(unsigned long long)w172[2],(unsigned long long)w172[3],
            (unsigned long long)w172[4],(unsigned long long)w172[5],(unsigned long long)w172[6],(unsigned long long)w172[7],
            (unsigned long long)w172[8],(unsigned long long)t172[0],(unsigned long long)t172[1],
            // uploads over 256 B, alternating frames: count/bytes/ticks with memcpy, then with the prefetching copy
            (unsigned long long)c172[0],(unsigned long long)c172[1],(unsigned long long)c172[2],
            (unsigned long long)c172[3],(unsigned long long)c172[4],(unsigned long long)c172[5]);
        uint64_t t173[3]{}; // RL-NX (Stage173): cumulative; terrain tile draws, tiles in them, tiles that went back to strips
        rlnxTileTotals(t173);
        uint64_t g173[5]{}; // large vertex arrays: attributes served, bytes copied, arrays started, changed, copied again after a pass
        rlnxGrowingTotals(g173);
        pc_log_line("[pm-173] t=%.1f tile_draws=%llu tiles=%llu as_strips=%llu grow_served=%llu grow_bytes=%llu grow_new=%llu grow_changed=%llu grow_moved=%llu",
            t,(unsigned long long)t173[0],(unsigned long long)t173[1],(unsigned long long)t173[2],(unsigned long long)g173[0],
            (unsigned long long)g173[1],(unsigned long long)g173[2],(unsigned long long)g173[3],(unsigned long long)g173[4]);
        uint64_t j173[6]{}; // terrain vertex jobs: builds, rows, vertices, rows built by the waiting game / graphics thread, refused builds
        rlnxTerrainJobTotals(j173);
        uint64_t d175[4]{}; // RL-NX (Stage175): terrain that did not fit the vertex buffer (missing tiles); dropped must stay 0
        rlnxTerrainDropped(d175);
        pc_log_line("[pm-175t] t=%.1f builds=%llu with_drops=%llu rows_dropped=%llu most_verts=%llu", t, (unsigned long long)d175[3],
            (unsigned long long)d175[0], (unsigned long long)d175[1], (unsigned long long)d175[2]);
        pc_log_line("[pm-173t] t=%.1f builds=%llu rows=%llu verts=%llu by_game=%llu by_gfx=%llu refused=%llu",
            t,(unsigned long long)j173[0],(unsigned long long)j173[1],(unsigned long long)j173[2],(unsigned long long)j173[3],
            (unsigned long long)j173[4],(unsigned long long)j173[5]);
        uint64_t mb156[10]{}; // RL-NX (Stage156c)
        rlnxMtxBatchTotals(mb156);
        pc_log_line("[pm-156] t=%.1f hits=%llu flushes=%llu r_dirty=%llu r_tex=%llu r_nopool=%llu r_mask=%llu r_vtx=%llu r_cap=%llu r_prev=%llu r_other=%llu",
            t,(unsigned long long)mb156[0],(unsigned long long)mb156[1],(unsigned long long)mb156[2],
            (unsigned long long)mb156[3],(unsigned long long)mb156[4],(unsigned long long)mb156[5],
            (unsigned long long)mb156[6],(unsigned long long)mb156[7],(unsigned long long)mb156[8],
            (unsigned long long)mb156[9]);
        // RL-NX (Stage168): cumulative; ref = zfreeze reference triangles, *_same = writes Core 0 decoded only to reject.
        uint64_t t168[10]{};
        rlnxTotals168(t168);
        pc_log_line("[pm-168] t=%.1f ref=%llu ref_skipped=%llu bp=%llu bp_same=%llu xf=%llu xf_same=%llu cp=%llu cp_same=%llu nbt=%llu nbt_read=%llu",
            t,(unsigned long long)t168[0],(unsigned long long)t168[1],(unsigned long long)t168[2],(unsigned long long)t168[3],
            (unsigned long long)t168[4],(unsigned long long)t168[5],(unsigned long long)t168[6],(unsigned long long)t168[7],
            (unsigned long long)t168[8],(unsigned long long)t168[9]);
        // RL-NX (Stage189): cumulative; ground strips drawn again for shadows, of them skipped, their vertices, of them drawn
        uint64_t t189[4]{};
        rlnxTotals189(t189);
        pc_log_line("[pm-189] t=%.1f shadow_strips=%llu skipped=%llu verts=%llu drawn=%llu", t, (unsigned long long)t189[0],
                    (unsigned long long)t189[1], (unsigned long long)t189[2], (unsigned long long)t189[3]);
        uint64_t t175[8]{}; // RL-NX (Stage175)
        rlnxTotals175(t175);
        // RL-NX (Stage186): cumulative; piece draws, pieces in them, refused: shader being built, other state, no room; lost draws
        uint64_t t186[6]{};
        rlnxPieceTotals(t186);
        pc_log_line("[pm-186] t=%.1f piece_draws=%llu pieces=%llu not_ready=%llu differs=%llu no_room=%llu lost=%llu", t,
                    (unsigned long long)t186[0], (unsigned long long)t186[1], (unsigned long long)t186[2], (unsigned long long)t186[3],
                    (unsigned long long)t186[4], (unsigned long long)t186[5]);
        pc_log_line("[pm-175] t=%.1f drop_bp=%llu drop_cp=%llu drop_xf=%llu drop_bad=%llu materials=%llu known=%llu uniforms=%llu mat_bad=%llu tile_rebased=%llu", t,
                    (unsigned long long)t175[0], (unsigned long long)t175[1], (unsigned long long)t175[2], (unsigned long long)t175[3],
                    (unsigned long long)t175[4], (unsigned long long)t175[5], (unsigned long long)t175[6], (unsigned long long)t175[7], (unsigned long long)rlnxTileRebased());
        // RL-NX (Stage149): cumulative burst-path totals (gx_fifo.cpp B149 order); difference consecutive lines.
        // Entry: gather_miss/small_miss = inline 32-byte guard failed, loop = append tail loop.
        // Outcome inside burst32: dual (fast), push (raw window full or no sink), walk, halted, cprun, unlinked, lost.
        // Guard (linked slow path only): noread, bp, rp, wp, async.
        uint64_t b[15]{};
        rlnxBurstTotals(b);
        pc_log_line("[pm-149] t=%.1f gather_miss=%llu small_miss=%llu loop=%llu lost=%llu unlinked=%llu dual=%llu push=%llu walk=%llu halted=%llu cprun=%llu g_noread=%llu g_bp=%llu g_rp=%llu g_wp=%llu g_async=%llu",
            t,(unsigned long long)b[0],(unsigned long long)b[1],(unsigned long long)b[2],(unsigned long long)b[3],
            (unsigned long long)b[4],(unsigned long long)b[5],(unsigned long long)b[6],(unsigned long long)b[7],
            (unsigned long long)b[8],(unsigned long long)b[9],(unsigned long long)b[10],(unsigned long long)b[11],
            (unsigned long long)b[12],(unsigned long long)b[13],(unsigned long long)b[14]);
        // RL-NX (Stage150): cumulative native decline reasons; difference consecutive lines.
        // begin (80033130): calls, guard, fifo, span, dirty0, dirty1264. bounds (7FC09B68): calls, guard, gqr, f1, span.
        // walk (7FCBE5F0): native calls, fallbacks to the original.
        uint64_t bw[6]{}, sw[5]{}, ww[2]{};
        rt::rlnxBeginCleanWhy(bw);
        rt::rlnxSegmentBoundsWhy(sw);
        rt::rlnxTerrainWalkTotals(ww);
        pc_log_line("[pm-150] t=%.1f begin=%llu b_guard=%llu b_fifo=%llu b_span=%llu b_dirty0=%llu b_dirty1264=%llu bounds=%llu s_guard=%llu s_gqr=%llu s_f1=%llu s_span=%llu walk=%llu walk_fb=%llu",
            t,(unsigned long long)bw[0],(unsigned long long)bw[1],(unsigned long long)bw[2],(unsigned long long)bw[3],
            (unsigned long long)bw[4],(unsigned long long)bw[5],(unsigned long long)sw[0],(unsigned long long)sw[1],
            (unsigned long long)sw[2],(unsigned long long)sw[3],(unsigned long long)sw[4],
            (unsigned long long)ww[0],(unsigned long long)ww[1]);
    }
    uint64_t ns[256]{}, active[256]{}, previous[s136::Events138]{};
    unsigned count=0, over[5]{}, streak=0, longest=0;
    void reset(bool first) {
        count=0;
        if (first) {
            streak=0;
            for (auto& a:s145::totals) a.exchange(0,std::memory_order_relaxed);
        }
        longest=0;
        for (auto& n:over) n=0;
        for (unsigned i=0;i<s136::Events138;++i)
            previous[i]=s136::totals138[i].published.load(std::memory_order_relaxed);
    }
    void sample(uint64_t elapsed,uint64_t idle) {
        if(count<256) {
            ns[count]=elapsed;
            active[count++]=elapsed>idle ? elapsed-idle : 0;
        }
        constexpr uint64_t limits[]={16666667,20000000,25000000,33400000,50000000};
        for(unsigned i=0;i<5;++i) over[i]+=elapsed>limits[i];
        streak=elapsed>limits[0] ? streak+1 : 0;
        longest=std::max(longest,streak);
    }
    void report(double t) {
        if(!count) return;
        std::sort(ns,ns+count);
        std::sort(active,active+count);
        auto q=[&](unsigned p){return (count*p+99)/100-1;};
        pc_log_line("[pm-pace] t=%.1f n=%u p50=%.3f p95=%.3f p99=%.3f max=%.3f nonidle50=%.3f nonidle99=%.3f over16=%u over20=%u over25=%u over33=%u over50=%u streak=%u",
          t,count,ns[q(50)]/1e6,ns[q(95)]/1e6,ns[q(99)]/1e6,ns[count-1]/1e6,
          active[q(50)]/1e6,active[q(99)]/1e6,over[0],over[1],over[2],over[3],over[4],longest);
        unsigned long long v[s136::Events138];
        for(unsigned i=0;i<s136::Events138;++i)
            v[i]=s136::totals138[i].published.load(std::memory_order_relaxed)-previous[i];
        pc_log_line("[pm-138] t=%.1f enabled=%d grid=%llu grid_fallback=%llu cull=%llu objects=%llu meshes=%llu indices=%llu prefix_bytes=%llu array_hits=%llu tex_skips=%llu packet_bytes=%llu grid_hits=%llu grid_new=%llu",
          t,int(s136::on(s136::Stage138)),v[0],v[1],v[2],v[3],v[4],v[5],v[6],v[7],v[8],v[9],v[10],v[11]);
        // Stage139. Rows queued and rows merged are separate pipeline stages.
        pc_log_line("[pm-139] t=%.1f emit4=%llu emit6=%llu emit10=%llu emit18=%llu direct=%llu stride=%llu split=%llu single=%llu state=%llu layout=%llu runs=%llu queued=%llu bulk=%llu replay=%llu tile=%llu",
          t,v[12],v[13],v[14],v[15],v[16],v[17],v[18],v[19],v[20],v[21],v[22],v[23],v[24],v[25],v[26]);
        pc_log_line("[pm-140] t=%.1f draw=%llu grid=%llu mesh=%llu",
          t,v[s136::FusedDraw],v[s136::FusedGrid],v[s136::FusedMesh]);
        pc_log_line("[pm-141] t=%.1f chain=%llu small_draw=%llu small_grid=%llu blocks=%llu",
          t,v[s136::ChainTiles],v[s136::PackedDraw],v[s136::PackedGrid],v[s136::PackedBlocks]);
        pc_log_line("[pm-142] t=%.1f strip_x=%llu strip_z=%llu blended=%llu shadow_fast=%llu shadow_scalar=%llu bp_space=%llu halted_bytes=%llu unlinked_bytes=%llu",
          t,v[s136::StripX],v[s136::StripZ],v[s136::Blended],v[s136::ShadowFast],v[s136::ShadowScalar],
          v[s136::BpSpace],v[s136::Halted],v[s136::Unlinked]);
    }
} window138;
uint64_t g_hist[4] = {};  // frames up to 16.7 ms, 33.3 ms, 50 ms, longer
uint64_t g_hitches = 0, g_hitchesPrinted = 0, g_costTicks = 0, g_frameNo = 0;
Handle g_thrHandle[kThreads];
const char* g_thrName[kThreads];
uint64_t g_thrStart[kThreads];
rt::gfx::BridgeWorkTicks g_bridgeWorkStart{};  // RL-NX:
RlNativeJobTotals g_nativeJobStart{}; // RL-NX: cumulative array work.
RlTexJobTotals g_texJobStart{};  // RL-NX: cumulative decode batches.
bool g_bridgeTimingWindow = false;  // RL-NX: omit windows that began with timing off.
int g_thrCore[kThreads];  // RL-NX: pinned core at the start of the sample window.
int g_thrCount = 0;
double g_sessionStartS = -1;

uint64_t now_ns() { return armTicksToNs(armGetSystemTick()); }
double ticks_ms(uint64_t t) { return double(armTicksToNs(t)) / 1e6; }

// CPU ticks a thread has run (all cores). InfoType_ThreadTickCount is 13.0.0+; older firmware has the
// deprecated id.
uint64_t thread_ticks(Handle h) {
    u64 t = 0;
    if (R_FAILED(svcGetInfo(&t, InfoType_ThreadTickCount, h, u64(-1))) &&
        R_FAILED(svcGetInfo(&t, InfoType_ThreadTickCountDeprecated, h, u64(-1))))
        return 0;
    return t;
}

// RL-NX: Count only explicit single-core affinity. Multi-core masks cannot attribute total ticks to a core.
int pinned_core(Handle handle) {
    s32 preferred;
    u64 mask;
    if (R_FAILED(svcGetThreadCoreMask(&preferred, &mask, handle))) return -1;
    for (int core = 0; core < 3; ++core)
        if (mask == (1ull << core)) return core;
    return -1;
}

void threads_snapshot() {
    g_thrCount = rlnx_perf_threads(g_thrHandle, g_thrName, kThreads);
    for (int i = 0; i < g_thrCount; ++i) {
        g_thrStart[i] = thread_ticks(g_thrHandle[i]);
        g_thrCore[i] = pinned_core(g_thrHandle[i]);  // RL-NX:
    }
}

const char* mode_name() { return rlnxDocked() ? "dock" : "hh"; }  // RL-NX (Stage192): the live state

uint64_t io_sum(const uint64_t* now, const uint64_t* then) {
    uint64_t n = 0;
    for (int i = 0; i < RLPM_IO_BLOCKS; ++i) n += now[i] - then[i];
    return n;
}

// The slow frame just closed: what it alone spent, from the counters' change since the previous frame.
void hitch_line(uint64_t gameNs, uint64_t presentNs, const RlPmCounters& c, const RlPmDkTotals& d) {
    const RlPmCounters& p = g_prevFrame;
    const RlPmDkTotals& q = g_dkPrevFrame;
    pc_log_line("[hitch] frame=%llu ms=%.1f game=%.1f present=%.1f idle=%.1f dsp=%.1f disc=%.1f disc_kib=%llu "
                "audio=%.1f lcdma=%.1f pipe_wr=%llu io=%llu efb_rd=%llu lc=%llu psq_q=%llu draws=%llu copies=%llu "
                "tex_new=%llu tex_up_kib=%llu skipped=%llu uber=%llu shaders=%llu fence=%.1f burst_waits=%llu "
                "burst_ms=%.1f gxsync=%.1f lvl=%llu "
                "dr_gpsync=%.1f dr_gpall=%.1f dr_cpread=%.1f dr_ring=%.1f dr_state=%.1f dr_fifo=%.1f vm_fill=%llu "
                "vm_fault=%llu vm_fault_ms=%.2f",
                (unsigned long long)g_frameNo, double(gameNs + presentNs) / 1e6, double(gameNs) / 1e6,
                double(presentNs) / 1e6, ticks_ms(c.timerTicks[RLPM_IDLE] - p.timerTicks[RLPM_IDLE]),
                ticks_ms(c.timerTicks[RLPM_DSP] - p.timerTicks[RLPM_DSP]),
                ticks_ms(c.timerTicks[RLPM_DISC] - p.timerTicks[RLPM_DISC]),
                (unsigned long long)((c.discBytes - p.discBytes) >> 10),
                ticks_ms(c.timerTicks[RLPM_AUDIO] - p.timerTicks[RLPM_AUDIO]),
                ticks_ms(c.timerTicks[RLPM_LC_DMA] - p.timerTicks[RLPM_LC_DMA]),
                (unsigned long long)(c.ioWr[8] - p.ioWr[8]),
                (unsigned long long)(io_sum(c.ioWr, p.ioWr) + io_sum(c.ioRd, p.ioRd)),
                (unsigned long long)(c.ioRd[RLPM_IO_EFB] - p.ioRd[RLPM_IO_EFB]),
                (unsigned long long)(c.lcRd - p.lcRd + c.lcWr - p.lcWr),
                (unsigned long long)(c.psqLdQ - p.psqLdQ + c.psqStQ - p.psqStQ), (unsigned long long)(c.draws - p.draws),
                (unsigned long long)(c.copyTex - p.copyTex + c.copyXfb - p.copyXfb),
                (unsigned long long)(c.texNew - p.texNew), (unsigned long long)((c.auTexUpload - p.auTexUpload) >> 10),
                (unsigned long long)(c.auSkipped - p.auSkipped), (unsigned long long)(c.auUber - p.auUber),
                (unsigned long long)(d.shadersCompiled - q.shadersCompiled), double(d.fenceNs - q.fenceNs) / 1e6,
                (unsigned long long)(d.burstWaits - q.burstWaits), double(d.burstWaitNs - q.burstWaitNs) / 1e6,
                ticks_ms(c.timerTicks[RLPM_GXSYNC] - p.timerTicks[RLPM_GXSYNC]),  // RL-NX (9.53)
                (unsigned long long)c.level,
                // RL-NX (audit 2026-11-27): the drain by cause, and the VM region's soft fills / pager runs
                ticks_ms(c.drainTicks[RLPM_DRAIN_GPSYNC] - p.drainTicks[RLPM_DRAIN_GPSYNC]),
                ticks_ms(c.drainTicks[RLPM_DRAIN_GPALL] - p.drainTicks[RLPM_DRAIN_GPALL]),
                ticks_ms(c.drainTicks[RLPM_DRAIN_CPREAD] - p.drainTicks[RLPM_DRAIN_CPREAD]),
                ticks_ms(c.drainTicks[RLPM_DRAIN_RINGFULL] - p.drainTicks[RLPM_DRAIN_RINGFULL]),
                ticks_ms(c.drainTicks[RLPM_DRAIN_STATE] - p.drainTicks[RLPM_DRAIN_STATE]),
                ticks_ms(c.drainTicks[RLPM_DRAIN_FIFO] - p.drainTicks[RLPM_DRAIN_FIFO]),
                (unsigned long long)(c.vmFill - p.vmFill), (unsigned long long)(c.vmFault - p.vmFault),
                ticks_ms(c.vmFaultTicks - p.vmFaultTicks));
}

// The one-second lines (see the top of the file).
void window_lines(uint64_t nowNs, const RlPmCounters& c, const RlPmDkTotals& d) {
    const RlPmCounters& s = g_winStart;
    const RlPmDkTotals& k = g_dkStart;
    const double secs = double(nowNs - g_winStartNs) / 1e9;
    const double f = double(g_frames ? g_frames : 1);
    const double t = double(nowNs) / 1e9 - g_sessionStartS;
    auto perF = [&](uint64_t now, uint64_t then) { return double(now - then) / f; };
    auto msF = [&](int timer) { return ticks_ms(c.timerTicks[timer] - s.timerTicks[timer]) / f; };
    pc_log_line("[pm] t=%.1f lvl=%llu mode=%s fps=%.1f frames=%llu game=%.2f/%.2f present=%.2f/%.2f h16=%llu "
                "h33=%llu h50=%llu hx=%llu hitches=%llu idle=%.2f dsp=%.2f dsp_calls=%.1f disc=%.2f disc_kib=%.0f "
                "audio=%.2f lcdma=%.2f lcdma_kib=%.1f gxsync=%.2f gxsync_calls=%.1f pm_us=%.1f duration=%.6f", // RL-NX: actual reporting-window seconds.
                t, (unsigned long long)c.level, mode_name(), double(g_frames) / secs, (unsigned long long)g_frames,
                double(g_gameSum) / 1e6 / f, double(g_gameMax) / 1e6, double(g_presentSum) / 1e6 / f,
                double(g_presentMax) / 1e6, (unsigned long long)g_hist[0], (unsigned long long)g_hist[1],
                (unsigned long long)g_hist[2], (unsigned long long)g_hist[3], (unsigned long long)g_hitches,
                msF(RLPM_IDLE), msF(RLPM_DSP), perF(c.timerCalls[RLPM_DSP], s.timerCalls[RLPM_DSP]), msF(RLPM_DISC),
                double(c.discBytes - s.discBytes) / 1024.0, msF(RLPM_AUDIO), msF(RLPM_LC_DMA),
                double(c.lcDmaBytes - s.lcDmaBytes) / 1024.0 / f,
                msF(RLPM_GXSYNC), perF(c.timerCalls[RLPM_GXSYNC], s.timerCalls[RLPM_GXSYNC]),  // RL-NX (9.53)
                double(armTicksToNs(g_costTicks)) / 1e3 / f, secs); // RL-NX: retain precise elapsed time.
    window138.report(t);
    window138.workload(t);
    s136::report(t,f);
    // RL-NX (audit 2026-11-27): the gxsync wait by cause: ms per game frame / calls per game frame. gpsync, gpall,
    // cpread, ring, bigcmd, menu and state add up to the gxsync= field of [pm]; fifo is the wait for Aurora's FIFO
    // thread and is extra.
    {
        static const char* const kN[RLPM_DRAIN_N] = {"gpsync", "gpall", "cpread", "ring", "bigcmd", "menu", "state", "vblank", "vb_menu", "vb_switch", "vb_hotkey", "fifo"}  /* RL-NX (Stage 15) */;
        char b[300];
        int n = snprintf(b, sizeof b, "[pm-drain] t=%.1f", t);
        for (int i = 0; i < RLPM_DRAIN_N; ++i)
            n += snprintf(b + n, sizeof b - n, " %s=%.2f %s_n=%.2f", kN[i],
                          ticks_ms(c.drainTicks[i] - s.drainTicks[i]) / f, kN[i], perF(c.drainCalls[i], s.drainCalls[i]));
        pc_log_line("%s", b);
    }
    // RL-NX (audit 2026-11-27): the guest VM region. fill = soft-TLB refills per frame, fault = pager runs per frame
    // (pages the game had to bring in), fault_ms = their cost, pages = distinct 4 KiB pages missed per
    // frame (average), pages_max = the worst frame since start, pages_total = working set so far, flush/tlbie = invalidations per frame.
    pc_log_line("[pm-vm] t=%.1f fill=%.1f fault=%.2f fault_ms=%.3f pages=%.1f pages_max=%llu pages_total=%llu flush=%.2f "
                "tlbie=%.2f",
                t, perF(c.vmFill, s.vmFill), perF(c.vmFault, s.vmFault), ticks_ms(c.vmFaultTicks - s.vmFaultTicks) / f,
                perF(c.vmPagesFrame, s.vmPagesFrame), (unsigned long long)c.vmPagesFrameMax,
                (unsigned long long)c.vmPagesTotal, perF(c.vmFlush, s.vmFlush), perF(c.vmTlbie, s.vmTlbie));
    pc_log_line("[pm-mem] t=%.1f pipe_wr=%.0f cp_wr=%.0f pe_wr=%.0f vi_wr=%.0f pi_wr=%.0f mi_wr=%.0f dsp_wr=%.0f "
                "dsp_rd=%.0f exi_rw=%.0f cp_rd=%.0f pe_rd=%.0f pi_rd=%.0f vi_rd=%.0f efb_rd=%.0f efb_wr=%.0f "
                "io_other=%.0f vm_rd=%.0f vm_wr=%.0f lc_rd=%.0f lc_wr=%.0f other_rd=%.0f other_wr=%.0f psq_ld_q=%.0f "
                "psq_st_q=%.0f",
                t, perF(c.ioWr[8], s.ioWr[8]), perF(c.ioWr[0], s.ioWr[0]), perF(c.ioWr[1], s.ioWr[1]),
                perF(c.ioWr[2], s.ioWr[2]), perF(c.ioWr[3], s.ioWr[3]), perF(c.ioWr[4], s.ioWr[4]),
                perF(c.ioWr[5], s.ioWr[5]), perF(c.ioRd[5], s.ioRd[5]),
                perF(c.ioWr[6] + c.ioRd[6], s.ioWr[6] + s.ioRd[6]), perF(c.ioRd[0], s.ioRd[0]),
                perF(c.ioRd[1], s.ioRd[1]), perF(c.ioRd[3], s.ioRd[3]), perF(c.ioRd[2], s.ioRd[2]),
                perF(c.ioRd[RLPM_IO_EFB], s.ioRd[RLPM_IO_EFB]), perF(c.ioWr[RLPM_IO_EFB], s.ioWr[RLPM_IO_EFB]),
                perF(c.ioRd[RLPM_IO_OTHER] + c.ioWr[RLPM_IO_OTHER], s.ioRd[RLPM_IO_OTHER] + s.ioWr[RLPM_IO_OTHER]),
                perF(c.vmRd, s.vmRd), perF(c.vmWr, s.vmWr), perF(c.lcRd, s.lcRd), perF(c.lcWr, s.lcWr),
                perF(c.otherRd, s.otherRd), perF(c.otherWr, s.otherWr), perF(c.psqLdQ, s.psqLdQ),
                perF(c.psqStQ, s.psqStQ));
    pc_log_line("[pm-gx] t=%.1f draws=%.0f au_draws=%.0f au_merged=%.0f skipped=%llu uber=%llu queued=%llu "
                "created=%llu tex_new=%.1f tex_up_kib=%.1f arrays_kib=%.1f copy_tex=%.1f copy_tex_kpx=%.1f "
                "copy_xfb=%.1f copy_xfb_kpx=%.1f",
                t, perF(c.draws, s.draws), perF(c.auDraws, s.auDraws), perF(c.auMerged, s.auMerged),
                (unsigned long long)(c.auSkipped - s.auSkipped), (unsigned long long)(c.auUber - s.auUber),
                (unsigned long long)c.auQueued, (unsigned long long)c.auCreated, perF(c.texNew, s.texNew),
                perF(c.auTexUpload, s.auTexUpload) / 1024.0, perF(c.arrayBytes, s.arrayBytes) / 1024.0,
                perF(c.copyTex, s.copyTex), perF(c.copyTexPx, s.copyTexPx) / 1000.0, perF(c.copyXfb, s.copyXfb),
                perF(c.copyXfbPx, s.copyXfbPx) / 1000.0);
    const double pr = double(d.presents - k.presents ? d.presents - k.presents : 1);
    pc_log_line("[pm-dk] t=%.1f presents=%llu fence=%.2f acquire=%.2f record=%.2f submit=%.2f submits=%.1f "
                "burst_waits=%llu burst_ms=%.1f shaders=%llu shader_ms=%.0f shaders_waiting=%llu",
                t, (unsigned long long)(d.presents - k.presents), double(d.fenceNs - k.fenceNs) / 1e6 / pr,
                double(d.acquireNs - k.acquireNs) / 1e6 / pr, double(d.recordNs - k.recordNs) / 1e6 / pr,
                double(d.submitNs - k.submitNs) / 1e6 / pr, double(d.submits - k.submits) / pr,
                (unsigned long long)(d.burstWaits - k.burstWaits), double(d.burstWaitNs - k.burstWaitNs) / 1e6,
                (unsigned long long)(d.shadersCompiled - k.shadersCompiled),
                double(d.shaderCompileNs - k.shaderCompileNs) / 1e6, (unsigned long long)d.shadersWaiting);
    // Thread CPU: ticks run / ticks elapsed. Names are short and space-free for the parser.
    char buf[464];  // RL-NX: room for the pinned core totals.
    int len = snprintf(buf, sizeof buf, "[pm-thr] t=%.1f", t);
    uint64_t coreTicks[3] = {}, unassignedTicks = 0;  // RL-NX:
    const double winTicks = double(armNsToTicks(nowNs - g_winStartNs));
    for (int i = 0; i < g_thrCount; ++i) {  // RL-NX: account for every registered thread.
        const uint64_t now = thread_ticks(g_thrHandle[i]);
        const uint64_t elapsed = now >= g_thrStart[i] ? now - g_thrStart[i] : 0;  // RL-NX: a vanished thread can return zero.
        const int core = g_thrCore[i];
        if (core >= 0 && core == pinned_core(g_thrHandle[i])) coreTicks[core] += elapsed;  // RL-NX:
        else unassignedTicks += elapsed;
        if (len >= int(sizeof buf) - 100) continue;  // RL-NX: reserve room for the core totals.
        char name[24];
        snprintf(name, sizeof name, "%s", g_thrName[i]);
        for (char* q = name; *q; ++q)
            if (*q == ' ') *q = '_';
        len += snprintf(buf + len, sizeof buf - len, " %s=%.0f", name, 100.0 * double(elapsed) / winTicks);  // RL-NX:
    }
    // RL-NX: CPU percent of one core, summed before rounding. unassigned includes multi-core or changed masks.
    snprintf(buf + len, sizeof buf - len, " c0=%.1f c1=%.1f c2=%.1f unassigned=%.1f",
             100.0 * coreTicks[0] / winTicks, 100.0 * coreTicks[1] / winTicks, 100.0 * coreTicks[2] / winTicks,
             100.0 * unassignedTicks / winTicks);
    pc_log_line("%s", buf);
    // RL-NX: Inclusive elapsed kernel spans and caller wait, not hardware speed claims.
    // RL-NX: Nested inclusive spans must not be added. Exclusive spans partition completed terrain work.
    uint64_t nativeTerrain[2];rlnxNativeTerrainTotals(nativeTerrain,nativeTerrain+1); // RL-NX:
    if(rlnxNativeTerrainOn()||nativeTerrain[0]!=g_nativeTerrainStart[0]||nativeTerrain[1]!=g_nativeTerrainStart[1])
        pc_log_line("[pm-terrain-native] t=%.1f native=%llu fallbacks=%llu",t,
          (unsigned long long)(nativeTerrain[0]-g_nativeTerrainStart[0]),
          (unsigned long long)(nativeTerrain[1]-g_nativeTerrainStart[1]));
    const auto terrain=rlnxTerrainTotals();
    static constexpr const char* roots[]={"bad28","bc054","bb73c"};
    for(unsigned i=0;i<3;++i)if(rlnxTerrainTimingOn()||terrain.started[i]!=g_terrainStart.started[i])
        pc_log_line("[pm-terrain] t=%.1f root=%s started=%llu calls=%llu inclusive=%.3f exclusive=%.3f",
          t,roots[i],(unsigned long long)(terrain.started[i]-g_terrainStart.started[i]),
          (unsigned long long)(terrain.calls[i]-g_terrainStart.calls[i]),
          ticks_ms(terrain.inclusive[i]-g_terrainStart.inclusive[i])/f,
          ticks_ms(terrain.exclusive[i]-g_terrainStart.exclusive[i])/f);
    uint64_t indices[4];rlnxIndexPatternsTotals(indices,indices+1,indices+2,indices+3);
    if(rlnxIndexPatternsOn()||indices[0]!=g_indexStart[0]||indices[3]!=g_indexStart[3])
        pc_log_line("[pm-index] t=%.1f patterns=%llu kib=%.1f rebased=%llu fallbacks=%llu",t,
          (unsigned long long)(indices[0]-g_indexStart[0]),double(indices[1]-g_indexStart[1])/1024.0,
          (unsigned long long)(indices[2]-g_indexStart[2]),(unsigned long long)(indices[3]-g_indexStart[3]));
    uint64_t uniformCalls, uniformBytes, uniformFallbacks; // RL-NX: copies removed, not GPU upload bytes removed.
    rlnxUniformDirectTotals(&uniformCalls,&uniformBytes,&uniformFallbacks);
    if(rlnxUniformDirectOn() || uniformCalls!=g_uniformCallsStart || uniformFallbacks!=g_uniformFallbacksStart)
        pc_log_line("[pm-uniform] t=%.1f direct=%llu avoided_kib=%.1f fallbacks=%llu",
                    t,(unsigned long long)(uniformCalls-g_uniformCallsStart),
                    double(uniformBytes-g_uniformBytesStart)/1024.0,
                    (unsigned long long)(uniformFallbacks-g_uniformFallbacksStart));
    // RL-NX: Cumulative counts distinguish an exercised candidate from an unused switch.
    if(rlnxInputOwnerOn()) {
        uint64_t polls,skips;rlnxInputOwnerTotals(&polls,&skips);
        pc_log_line("[pm-input-owner] t=%.1f polls_total=%llu worker_skips_total=%llu",t,(unsigned long long)polls,(unsigned long long)skips);
    }
    if(rlnxLightCacheOn()) {
        uint64_t hits,misses;rlnxLightCacheTotals(&hits,&misses);
        pc_log_line("[pm-light] t=%.1f hits_total=%llu misses_total=%llu",t,(unsigned long long)hits,(unsigned long long)misses);
    }
    // RL-NX: Stage 64 cumulative FIFO-owner snapshots; at most255 calls behind.
    // RL-NX: Stage 67 records consumed by FIFO, publication lags at most 255 records.
    // RL-NX: Stage69 consumed/reused preparation counts, not a measured speedup.
    if(rlnxGxTranslatorActive()) {
      uint64_t d[8];rlnxGxTranslatorTotals(d);
      pc_log_line("[pm-gx-translator] t=%.1f commands=%llu draws=%llu arrays=%llu textures=%llu tluts=%llu copies=%llu legacy_writes=%llu legacy_decodes=%llu",t,
       (unsigned long long)d[0],(unsigned long long)d[1],(unsigned long long)d[2],(unsigned long long)d[3],(unsigned long long)d[4],(unsigned long long)d[5],(unsigned long long)d[6],(unsigned long long)d[7]);
    }
    if(rlnxNativeSceneActive()) { // RL-NX (Stage87/90): actual native scene coordinator/cache/geometry/immediate telemetry.
      uint64_t s[12];rlnxNativeSceneTotals(s);
      pc_log_line("[pm-scene] t=%.1f batches=%llu draws=%llu imm=%llu imm_merged=%llu geom_hits=%llu geom_compiles=%llu mat_hits=%llu mat_compiles=%llu slice_reused=%llu slice_writes=%llu fallbacks=%llu passes=%llu",t,
       (unsigned long long)s[0],(unsigned long long)s[1],(unsigned long long)s[10],(unsigned long long)s[11],(unsigned long long)s[2],(unsigned long long)s[3],(unsigned long long)s[4],(unsigned long long)s[5],(unsigned long long)s[6],(unsigned long long)s[7],(unsigned long long)s[8],(unsigned long long)s[9]);
    }
    if(rlnxGxMeshesOn()) { // RL-NX: Stage75 cumulative coverage distinguishes actual eliminated work from mode selection.
      uint64_t m[9];rlnxGxMeshesTotals(m);
      pc_log_line("[pm-gx-mesh] t=%.1f hits=%llu admitted=%llu compiled=%llu draws_batched=%llu submissions=%llu fallback=%llu rejected=%llu live_bytes=%llu parallel_compiles=%llu",t,
       (unsigned long long)m[0],(unsigned long long)m[1],(unsigned long long)m[2],(unsigned long long)m[3],(unsigned long long)m[4],(unsigned long long)m[5],(unsigned long long)m[6],(unsigned long long)m[7],(unsigned long long)m[8]);
    }
    if(rlnxGxScheduledActive()) { // RL-NX: Stage73 prove preparation and async boundary progress on hardware.
      uint64_t q[6];rlnxGxScheduleTotals(q);
      pc_log_line("[pm-gx-schedule] t=%.1f queued=%llu executed=%llu bytes=%llu boundaries=%llu completed=%llu backpressure=%llu",t,
       (unsigned long long)q[0],(unsigned long long)q[1],(unsigned long long)q[2],(unsigned long long)q[3],(unsigned long long)q[4],(unsigned long long)q[5]);
    }
    if(rlnxGxPreparedOn()) {
      uint64_t d[6];rlnxGxPreparedTotals(d);
      pc_log_line("[pm-gx-prepared] t=%.1f plans=%llu draws=%llu bind_hits=%llu bind_misses=%llu sampler_hits=%llu sampler_misses=%llu",t,
        (unsigned long long)d[0],(unsigned long long)d[1],(unsigned long long)d[2],(unsigned long long)d[3],(unsigned long long)d[4],(unsigned long long)d[5]);
    }
    if(rlnxGxDecodedOn()){
        uint64_t d[6];rlnxGxDecodedTotals(d);
        pc_log_line("[pm-gx-decoded] t=%.1f bp=%llu cp=%llu xf=%llu draws=%llu arrays=%llu nonvertex_bytes=%llu",t,
            (unsigned long long)d[0],(unsigned long long)d[1],(unsigned long long)d[2],(unsigned long long)d[3],(unsigned long long)d[4],(unsigned long long)d[5]);
    }
    if(rlnxFifoLightBlockOn()){
        uint64_t calls,reused;rlnxFifoLightBlockTotals(&calls,&reused);
        pc_log_line("[pm-fifo-light] t=%.1f calls_total=%llu reused_total=%llu",t,(unsigned long long)calls,(unsigned long long)reused);
    }
    const auto arrays=rlnxNativeJobTotals();
    if(arrays.batches!=g_nativeJobStart.batches || rlnxNativeJobsEnabled())
        pc_log_line("[pm-native] t=%.1f batches=%llu elements=%llu caller=%.3f worker=%.3f caller_wait=%.3f busy_fallbacks=%llu",
                    t,(unsigned long long)(arrays.batches-g_nativeJobStart.batches),
                    (unsigned long long)(arrays.elements-g_nativeJobStart.elements),
                    ticks_ms(arrays.callerTicks-g_nativeJobStart.callerTicks)/f,
                    ticks_ms(arrays.workerTicks-g_nativeJobStart.workerTicks)/f,
                    ticks_ms(arrays.waitTicks-g_nativeJobStart.waitTicks)/f,
                    (unsigned long long)(arrays.busyFallbacks-g_nativeJobStart.busyFallbacks));
    const auto jobs = rlnxTexJobTotals();  // RL-NX: duration and wait per game frame.
    if (jobs.batches != g_texJobStart.batches || rlnxTexJobsEnabled()) {
        pc_log_line("[pm-job] t=%.1f tex_batches=%llu tex_rows=%llu caller=%.3f worker=%.3f caller_wait=%.3f busy_fallbacks=%llu",
                    t, (unsigned long long)(jobs.batches - g_texJobStart.batches),
                    (unsigned long long)(jobs.rows - g_texJobStart.rows),
                    ticks_ms(jobs.callerTicks - g_texJobStart.callerTicks) / f,
                    ticks_ms(jobs.workerTicks - g_texJobStart.workerTicks) / f,
                    ticks_ms(jobs.waitTicks - g_texJobStart.waitTicks) / f,
                    (unsigned long long)(jobs.busyFallbacks - g_texJobStart.busyFallbacks));
    }
    if (g_bridgeTimingWindow && rt::gfx::bridgeTimingOn()) {  // RL-NX: elapsed spans, ms per game frame.
        const auto bridge = rt::gfx::bridgeWorkTicks();
        const auto bridge_ms = [&](rt::gfx::BridgeWork work) {
            const auto i = static_cast<unsigned>(work);
            return ticks_ms(bridge[i] - g_bridgeWorkStart[i]) / f;
        };
        pc_log_line("[pm-wk] t=%.1f bridge_parse=%.3f bridge_dl=%.3f bridge_tex=%.3f bridge_vtx=%.3f",
                    t, bridge_ms(rt::gfx::BridgeWork::Parse), bridge_ms(rt::gfx::BridgeWork::DisplayList),
                    bridge_ms(rt::gfx::BridgeWork::Texture), bridge_ms(rt::gfx::BridgeWork::Vertex));
    }
}

void window_reset(uint64_t nowNs, const RlPmCounters& c, const RlPmDkTotals& d) {
    g_winStart = c;
    g_dkStart = d;
    window138.reset(!g_winStartNs);
    g_winStartNs = nowNs;
    g_frames = g_gameSum = g_gameMax = g_presentSum = g_presentMax = 0;
    std::memset(g_hist, 0, sizeof g_hist);
    g_hitches = g_hitchesPrinted = g_costTicks = 0;
    threads_snapshot();
    rlnxNativeTerrainTotals(g_nativeTerrainStart,g_nativeTerrainStart+1); // RL-NX:
    g_terrainStart=rlnxTerrainTotals(); // RL-NX:
    rlnxIndexPatternsTotals(g_indexStart,g_indexStart+1,g_indexStart+2,g_indexStart+3); // RL-NX:
    rlnxUniformDirectTotals(&g_uniformCallsStart,&g_uniformBytesStart,&g_uniformFallbacksStart); // RL-NX:
    g_nativeJobStart=rlnxNativeJobTotals(); // RL-NX:
    g_texJobStart = rlnxTexJobTotals();  // RL-NX:
    g_bridgeTimingWindow = rt::gfx::bridgeTimingOn();  // RL-NX:
    if (g_bridgeTimingWindow) g_bridgeWorkStart = rt::gfx::bridgeWorkTicks();
}

}  // namespace

// The - menu's GPU TIMING row: switch/deko/gpu_timing.cpp's per-pass GPU timestamps (one sampled frame in
// 120, "gpu time #N" lines; every 5th sample also times each draw, "gpu draws #N"). Off by default: the
// draw probe frames are slower than the others. deko_glue_switch.cpp's sfaProfEnabled reads it.
std::atomic<bool> g_gpuTiming{false};
extern "C" int rlnxGpuTimingEnabled(void) { return g_gpuTiming.load(std::memory_order_relaxed) ? 1 : 0; }
extern "C" void rlnxGpuTimingSet(int on) {
    g_gpuTiming.store(on != 0, std::memory_order_relaxed);
    pc_log_line("[pm] GPU TIMING %s (gpu time / gpu draws lines)", on ? "on" : "off");
}

extern "C" void rlPmSetEnabled(int on) {
    if(!on) { uint64_t discard[4]; rl136heap(0,discard); }
    s145::enabled.store(on!=0,std::memory_order_relaxed);
    g_on.store(on != 0, std::memory_order_relaxed);
    g_resetWant.store(true, std::memory_order_release);  // RL-NX (Stage 13): the reporter thread starts a fresh window
    pc_log_line("[pm] PERF LOG %s", on ? "on" : "off");
}

extern "C" int rlPmEnabled(void) {
    if (!g_envRead) {  // boot.cfg is in the environment by the first frame (menu_switch.cpp has the same note)
        g_envRead = true;
        const char* e = getenv("R2_PERFLOG");
        if (e != nullptr && *e == '0') g_on.store(false, std::memory_order_relaxed);
        s145::enabled.store(g_on.load(std::memory_order_relaxed),std::memory_order_relaxed);
    }
    return g_on.load(std::memory_order_relaxed) ? 1 : 0;
}

// RL-NX (Stage 13): the reporter runs on a thread of its own (it cost the game thread 1.2 ms a level-22 frame in the
// 17:09 audit, up to 4 ms in the worst second: formatting, the deko totals' shader lock, the thread tick reads). The game
// thread now only copies the counters at each frame end into a ring (one producer, one consumer); the thread, on the
// lowest core at background priority, wakes every 20 ms and turns each frame into the same window and [hitch] lines as
// before. pm_us is now that thread's time, not the game thread's. A full ring (the thread starved for ~1 s) drops frames
// and logs a "[pm] reporter dropped N frames" line.
namespace {
struct FrameRec {
    uint64_t gameNs, presentNs, nowNs, id136, flush136, replay145; unsigned phase;
    RlPmCounters c;
};
constexpr unsigned kRing = 64;
FrameRec* g_ring = nullptr;
std::atomic<unsigned> g_head{0}, g_tail{0};  // head: game thread writes; tail: reporter
std::atomic<uint64_t> g_dropped{0};
std::atomic<bool> g_stop{false}, g_exited{false};
std::thread* g_reporter = nullptr;  // never deleted (a joinable std::thread destroyed at exit would terminate)
bool g_reporterTried = false;

void report_frame(uint64_t gameNs, uint64_t presentNs, uint64_t nowNs, const RlPmCounters& c);

void reporter_main() {
    melee_nx_perf_background_thread("perf log");
    while (!g_stop.load(std::memory_order_relaxed)) {
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
        if (g_resetWant.exchange(false, std::memory_order_acquire)) {
            g_winStartNs = 0;  // rlPmSetEnabled: a fresh window
        }
        unsigned t = g_tail.load(std::memory_order_relaxed);
        while (t != g_head.load(std::memory_order_acquire)) {
            const FrameRec& r = g_ring[t % kRing];
            if (g_winStartNs) s136::phaseMask |= 1u<<r.phase;
            else s136::phaseMask=0;
            if (s136::on(s136::Detail) && g_winStartNs && r.id136) {
                const auto& c=r.c;
                auto elapsed=[&](unsigned i) {return (unsigned long long)(armTicksToNs(c.timerTicks[i]-g_prevFrame.timerTicks[i])/1000);};
                pc_log_line("[pm-frame] t=%.6f frame=%llu id=%llu lvl=%llu game_us=%llu end_us=%llu total_us=%llu phase=%s idle_us=%llu sync_us=%llu flush=%llu close=%llu",
                   double(r.nowNs)/1e9-g_sessionStartS,(unsigned long long)(g_frameNo+1),(unsigned long long)r.id136,
                   (unsigned long long)c.level,(unsigned long long)(r.gameNs/1000),(unsigned long long)(r.presentNs/1000),
                   (unsigned long long)((r.gameNs+r.presentNs)/1000),s136::label(1u<<r.phase),elapsed(RLPM_IDLE),elapsed(RLPM_GXSYNC),
                   (unsigned long long)(armTicksToNs(r.flush136)/1000),(unsigned long long)(r.nowNs/1000));
            }
            window138.replay(r.replay145);
            report_frame(r.gameNs, r.presentNs, r.nowNs, r.c);
            g_tail.store(++t, std::memory_order_release);
        }
        if (const uint64_t n = g_dropped.exchange(0, std::memory_order_relaxed))
            pc_log_line("[pm] reporter dropped %llu frames (ring full)", (unsigned long long)n);
    }
    g_exited.store(true, std::memory_order_release);
}
}  // namespace

// Game thread, once per game frame (prof_switch.cpp rlProfMark, at the next frame's start mark).
extern "C" void rlPmFrame(uint64_t gameNs, uint64_t presentNs) {
    if (!rlPmEnabled()) return;
    rlPmVmFrame();  // RL-NX (audit 2026-11-27): close this frame's distinct-page count before the copy below
    if (!g_reporter) {  // RL-NX (Stage 13): started with the first frame
        if (g_reporterTried) return;
        g_reporterTried = true;
        g_ring = static_cast<FrameRec*>(calloc(kRing, sizeof(FrameRec)));
        if (g_ring) g_reporter = new (std::nothrow) std::thread(reporter_main);
        pc_log_line("[pm] PERF LOG reporter: %s", g_reporter ? "on its own thread" : "could not start, no [pm] lines");
        if (!g_reporter) return;
    }
    const unsigned h = g_head.load(std::memory_order_relaxed);
    if (h - g_tail.load(std::memory_order_acquire) >= kRing) {
        g_dropped.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    FrameRec& r = g_ring[h % kRing];
    r.replay145 = rlReplayProgress145();
    r.gameNs = gameNs;
    r.presentNs = presentNs;
    r.nowNs = armTicksToNs(armGetSystemTick());
    r.phase=rt::gfx::menuOpen()?5:phase136.load(std::memory_order_relaxed);
    r.id136=s136::handoffId.load(std::memory_order_acquire);
    r.flush136=s136::lastFlush.load(std::memory_order_relaxed);
    r.c = rl_pm;  // copied once: every value of the frame comes from the same moment
    g_head.store(h + 1, std::memory_order_release);
}

// RL-NX (Stage 13): the Switch relaunch - ends the reporter thread (kartpad_end_threads waits for pthreads).
extern "C" void rlPmShutdown(void) {
    if (!g_reporter) return;
    g_stop.store(true, std::memory_order_relaxed);
    for (int i = 0; i < 2000 && !g_exited.load(std::memory_order_acquire); i++) std::this_thread::sleep_for(std::chrono::milliseconds(1));
    pc_log_line("[pm] PERF LOG reporter %s", g_exited.load() ? "ended" : "did not end in 2 s");
    g_reporter->detach();
    g_reporter = nullptr;
}

namespace {
// RL-NX (Stage 13): the reporter thread's work for one frame (was rlPmFrame's body on the game thread).
void report_frame(uint64_t gameNs, uint64_t presentNs, uint64_t nowNs, const RlPmCounters& c) {
    const uint64_t t0 = armGetSystemTick();
    RlPmDkTotals d;
    rlnx_dk_totals(&d);
    ++g_frameNo;
    if (g_winStartNs == 0) {
        if (g_sessionStartS < 0) {
            g_sessionStartS = double(nowNs) / 1e9;
            pc_log_line("[pm] PERF LOG: [pm] [pm-mem] [pm-gx] [pm-dk] [pm-thr] each second (times ms per game "
                        "frame, counts per game frame unless named), [hitch] for frames over %llu ms; "
                        "switch/tools/perf_report.py reads them",
                        (unsigned long long)(kHitchNs / 1000000));
        }
        window_reset(nowNs, c, d);
        g_prevFrame = c;
        g_dkPrevFrame = d;
        return;
    }
    const uint64_t total = gameNs + presentNs;
    if(s136::on(s136::Detail)) {
        s136::timelines();
    }
    window138.sample(total,armTicksToNs(c.timerTicks[RLPM_IDLE]-g_prevFrame.timerTicks[RLPM_IDLE]));
    ++g_frames;
    g_gameSum += gameNs;
    g_presentSum += presentNs;
    g_gameMax = gameNs > g_gameMax ? gameNs : g_gameMax;
    g_presentMax = presentNs > g_presentMax ? presentNs : g_presentMax;
    g_hist[total <= 16700000ull ? 0 : total <= 33400000ull ? 1 : total <= kHitchNs ? 2 : 3]++;
    if (total > kHitchNs) {
        ++g_hitches;
        if (g_hitchesPrinted < kHitchLinesPerWindow) {
            ++g_hitchesPrinted;
            hitch_line(gameNs, presentNs, c, d);
        }
    }
    g_prevFrame = c;
    g_dkPrevFrame = d;
    if (nowNs - g_winStartNs >= kWindowNs) {
        window_lines(nowNs, c, d);
        window_reset(nowNs, c, d);
    }
    g_costTicks += armGetSystemTick() - t0;  // this reporter's own time (the [pm] line's pm_us; Stage 13: its thread's)
}
}  // namespace
