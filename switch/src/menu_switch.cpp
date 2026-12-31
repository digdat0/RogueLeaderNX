// RL-NX (Stage136): optional hardware experiments.
#ifdef __SWITCH__
#include "../deko/stage136.h"
#include "../../src/runtime/gfx/resolution.h"  // RL-NX (Stage170)
#include "../../src/runtime/stick_options.h"  // RL-NX (Stage176)
#endif
// RL-NX: the - menu. Tapping Minus on the controller opens a compact options panel over the running game and
// closes it again; the d-pad or the left stick (Stage178) moves, A (or right) switches the row under the cursor. It carries the port's
// run-time switches (the frame rate counter, the [stats] log lines, the 1 kHz profiler) rather than the
// desktop settings UI, which is not part of this build (gfx/menu.cpp is parked: switch/CMakeLists.txt lists it).
//
// Two threads touch it:
//   - menuDraw() runs on the guest thread once a game frame (gx_bridge.cpp endFrame). It reads the presses
//     hotkeys::tick() latched (one SDL controller query a vblank, shared with the hotkeys) and changes state.
//   - rl_nx_menu_draw() runs on Aurora's render worker inside the present pass (deko/device.cpp), after the
//     game's picture and the R2_FPS counter, using the same 3x5 text pass (switch/deko/pattern.cpp).
// So the state the drawing reads is atomic. While the panel is open menuOpen() is true, which makes input.cpp
// hand the game idle controllers and turns the hotkeys off - A switches a row instead of firing.
//
// A tap means Minus pressed and released with nothing else pressed while it was held (hotkeys.cpp): Minus is
// also the modifier of the save-state hotkeys (Minus + RB / LB / d-pad), which must not open the panel.
#include <switch.h>

#include <atomic>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <iterator>  // RL-NX (Stage194)
#include <string>  // RL-NX: savePrefs keeps the file's other lines
#include <sys/stat.h>  // RL-NX: mkdir for config/

#include "input_tape.h" // RL-NX: plain API, no ctx.h in GCC menu.
#include "hotkeys.h"  // RL-NX: the - menu's presses (SDL path)
#include "settings_repair.h"  // RL-NX (Stage188): which rows are the player's
#include "settings.h"  // RL-NX (Stage176): cheats, skips and stick settings the game code reads
#include "gfx/bridge_timing.h"  // RL-NX: the worker timing switch.
#include "native_jobs.h" // RL-NX: independent native array workers.
#include "tex_jobs.h"  // RL-NX:

namespace rt { void clockForceHour(int hour); int clockForcedHour(); }  // RL-NX (Stage194): runtime.h
namespace rt {
void logf(const char* tag, const char* fmt, ...);  // runtime.h, which pulls ctx.h (Clang only)
bool cinematicSkip();  // RL-NX (Stage176): a cutscene is being skipped (hle_game.cpp)
}

// RL-NX: gx_bridge.h pulls in ctx.h, which needs Clang (its atomics use __builtin_rotateleft32) and
// this file is built by the C++ compiler rl_entry uses for its plain sources: the entry points it
// needs are declared here instead.
namespace rt::gfx {
void setStatsEnabled(bool on);
void setVertexLayoutCache(bool on);  // RL-NX: gx_bridge.cpp
bool vertexLayoutCacheOn();  // RL-NX:
void setBridgeBpFast(bool on); bool bridgeBpFastOn(); // RL-NX: Stage 63 common BP dispatch.
void setBridgeThread(bool on);  // RL-NX (9.53): GX THREAD - GX commands decoded on the bridge worker
bool bridgeThreadOn();
void setGpThread(bool on);  // RL-NX (9.57): GP THREAD - the CP stream split on the bridge worker
bool gpThreadOn();
void setGpRaw(bool on);  // RL-NX (Stage 6): GP RAW - the worker splits the raw CP bytes (no walker on the game thread)
bool gpRawOn();
void setAsyncVblank(bool on);  // RL-NX (audit 2026-11-27): ASYNC VBLANK
bool asyncVblankOn();
void setCpLag(bool on);  // RL-NX (Stage 11): CP LAG - with GP RAW, CP register reads report the worker's progress (no drain)
bool cpLagOn();
void setHdTextures(bool on);  // RL-NX (Stage 12): HD TEXTURES - Dolphin-format packs from sdmc:/switch/RogueLeader-NX/mods/hd
bool hdTexturesOn();
void setResolution(int index);  // RL-NX (Stage170): RESOLUTION (gx_bridge.cpp, resolution.h)
void setDocked1080(bool on);    // RL-NX (Stage192): DOCKED
bool docked1080On();
int resolutionIndex();
}
namespace rt::input {
bool rumbleOn();  // RL-NX (2026-11-27): RUMBLE / INVERT FLIGHT rows (input.cpp)
void setRumbleOn(bool on);
bool invertFlightOn();
void setInvertFlight(bool on);
}
extern "C" void rlUpdaterActivate(void);  // RL-NX (2026-11-27): the UPDATE row (updater_switch.cpp)
extern "C" int rlUpdaterState(int* percent, char* tag, size_t tagSize);
extern "C" void rlUpdaterMessage(char* out, size_t size);
extern "C" void rl_log_set_extra(int on);  // RL-NX (2026-11-27): GAME LOGGING row (log_switch.cpp)
extern "C" int rl_log_extra_on;
extern "C" const char rl_nx_version_label[];  // RL-NX (2026-11-27): "v0.1.0 4561" (main_switch.cpp)
namespace rt {
void gxSetFastPipe(bool on);  // RL-NX (Stage 4): FAST PIPE - gather pipe stores straight into the buffer (gx_fifo.cpp)
bool gxFastPipe();
void setRegCall(bool on); // RL-NX: integer leaf host-register calls.
extern bool g_regCallEnabled; // RL-NX: guest thread reads the saved switch.
void setNativeMtx(bool on);  // RL-NX (Stage 9): NATIVE MTX - the matrix natives (hle_mtx.cpp)
bool nativeMtxOn();
void musyxSetFast(bool on);  // RL-NX (audit 2026-11-27): DSP FAST (hw/musyx_dsp.cpp)
bool musyxFastOn();
void musyxSetDspThread(bool on);  // RL-NX (Stage 13): DSP THREAD - MusyX command lists mixed on their own thread
bool musyxDspThreadOn();
void setNativeMovie(bool on);  // RL-NX (Stage 10): NATIVE MOVIE - .movie frames through libjpeg-turbo (hle_movie.cpp)
bool nativeMovieOn();
void setFmRoAlias(bool on);  // RL-NX (Stage 16c): FM RO ALIAS (vm.cpp)
bool fmRoAliasOn();
void setFmVmAlias(bool on);  // RL-NX: vm.cpp
bool fmVmAliasOn();  // RL-NX:
void setFmDirtyFill(bool on);  // RL-NX (Stage 16g): FM DIRTY FILL (vm.cpp)
bool fmDirtyFillOn();
void setNativeVectors(bool on); // RL-NX: Stage 24.
bool nativeVectorsOn();
void setPsq37(bool); bool psq37On(); // RL-NX: Stage 39 independent loop controls.
void setPsq33(bool); bool psq33On(); // RL-NX:
void setSlowLeaf(bool on);  // RL-NX (Stage 40): SLOW LEAF (memory_switch.cpp)
bool slowLeafOn();
// RL-NX: Stage 41. Persisted native controls.
void hotNativeBoot(bool,bool); void setHotMaster(bool); void setHotLights(bool);
bool hotMasterOn(); bool hotLightsOn();
void hotCollisionBoot(bool); void setHotCollision(bool); bool hotCollisionOn(); // RL-NX: Stage 42.
void hotCullingBoot(bool); void setHotCulling(bool); bool hotCullingOn(); // RL-NX: Stage 43.
void hotObjectsBoot(bool); void setHotObjects(bool); bool hotObjectsOn(); // RL-NX: Stage 45.
void hotDrawingBoot(bool); void setHotDrawing(bool); bool hotDrawingOn(); // RL-NX: Stage 46.
void hotRanksBoot(bool); void setHotRanks(bool); bool hotRanksOn(); // RL-NX: Stage 48.
void hotTerrainWalkBoot(); // RL-NX (Stage150): native HeightTerrainWalk per-address control (hle_terrain_walk.cpp)
void hotOtherGroupsBoot(bool,bool); void setHotTerrain(bool); void setHotLarge(bool); bool hotTerrainOn(); bool hotLargeOn();
void setPsqLoop(bool on); // RL-NX: single-loop quantization specialization.
bool psqLoopOn(); // RL-NX: // RL-NX: Stage 24.
void setNativeFifo(bool on); // RL-NX: Stage 23.
bool nativeFifoOn(); // RL-NX: Stage 23.
void setNativeReverb(bool on); // RL-NX: Stage 22a.
bool nativeReverbOn(); // RL-NX: Stage 22a.
bool vmFrameOn(); // RL-NX: Stage 16l.
void setVmFrame(bool on); // RL-NX: Stage 16l.
void setVmCheck(bool on);  // RL-NX (Stage 16h): VM CHECK (vm.cpp)
bool vmCheckOn();
void setStallTrace(bool on);  // RL-NX: watchdog guest/device snapshots.
bool stallTraceOn();  // RL-NX:
void vmCensusSet(bool on);  // RL-NX (Stage 9): VM CENSUS - VM access sites to logs/vmcensus.txt (memory_switch.cpp)
bool vmCensusOn();
}
namespace rt::audio {
void setThreaded(bool on);  // RL-NX (9.57): AUDIO THREAD - audout calls on their own thread (audio_switch.cpp)
bool threaded();
}

// The deko3d text pass and the present-rate counter (deko/dk.h). Declared rather than included: this file has
// no other use for deko3d, and these are the signatures dk.h, pattern.cpp and device.cpp already agree on.
namespace swdk {
void draw_text(int left, int top, int scale, const char* const* lines, int count, const float fg[4],
               const float bg[4]);
void draw_rect(int left, int top, int width, int height, const float color[4]);
void surface_size(int* w, int* h);  // RL-NX: swapchain pixels
bool overlay_fps_enabled();     // the top-middle "FPS N" counter (frames actually presented), R2_FPS
void overlay_fps_set(bool on);  // switched by the FRAME RATE row
}  // namespace swdk

extern "C" void rlProfSetEnabled(int on);
extern "C" int rlProfEnabled(void);
extern "C" void rlPmSetEnabled(int on);       // RL-NX: PERF LOG lines (perfmon_switch.cpp)
extern "C" int rlPmEnabled(void);
extern "C" void rlnxGpuTimingSet(int on);     // RL-NX: GPU TIMING (perfmon_switch.cpp -> gpu_timing.cpp)
extern "C" int rlnxGpuTimingEnabled(void);
#ifdef AURORA_GFX_DEKO3D
extern "C" void aurora_set_direct_renderer(bool on); // RL-NX: NATIVE GX adapter switch.
extern "C" void aurora_set_native_cache(bool on); // RL-NX: Per-pass native object reuse.
extern "C" bool aurora_native_cache(); // RL-NX:
extern "C" bool aurora_direct_renderer(); // RL-NX: NATIVE GX adapter state.
#endif
extern "C" void aurora_set_frame_overlap(bool value);  // RL-NX (Stage 7): FRAME OVERLAP (extern/aurora/lib/aurora.cpp)
extern "C" bool aurora_frame_overlap(void);
extern "C" void rlnxClockInit(void);  // RL-NX: GPU 460.8 MHz handheld profile at boot (clock_switch.c); CPU BOOST row removed 2026-11-26

#if defined(RL_NX_FASTMEM) && !defined(RL_NX_FASTMEM_PROBE)
extern "C" {
__attribute__((visibility("hidden"))) bool g_rlFmProbe = false;  // RL-NX: read by the F accessors in ctx.h.
}
#endif

namespace rt::gfx {

// RL-NX (2026-11-27): two tabs. Game (FRAME RATE, HD TEXTURES) always; Debug (everything else) only with R2_DEBUG_MENU=1
// (config/settings.cfg), as SFA-NX's debug_menu=1. HD TEX 2048 is gone (the 2048 limit keeps its default, R2_HD_LIMIT=0 in settings.cfg lifts it).
// RL-NX: Aurora uniform serialization uses no runtime/ctx header in this GCC-built menu.
extern "C" void rlnxUniformDirectSet(int on);
extern "C" int rlnxUniformDirectOn();
// RL-NX: Stage 29 independent renderer optimization and diagnostic terrain meter.
extern "C" void rlnxIndexPatternsSet(int);
extern "C" int rlnxIndexPatternsOn();
extern "C" void rlnxTerrainTimingSet(int);
extern "C" int rlnxTerrainTimingOn();
extern "C" void rlnxNativeTerrainSet(int); // RL-NX: Stage 30.
extern "C" int rlnxNativeTerrainOn(); // RL-NX:
// RL-NX: Stage 38 independent saved A/B controls, default off; plain C ABI for GCC.
extern "C" void rlnxInputOwnerSet(int); extern "C" int rlnxInputOwnerOn();
extern "C" void rlnxNativeSceneSet(int); extern "C" int rlnxNativeSceneOn(); // RL-NX (Stage87): boot-latched native scene replacement.
extern "C" void rlnxGxMeshesSet(int); extern "C" int rlnxGxMeshesOn(); // RL-NX: Stage75 reusable native mesh submissions.
extern "C" void rlnxGxScheduledSet(int); extern "C" int rlnxGxScheduledOn(); // RL-NX: Stage73 boot-latched scheduler.
extern "C" void rlnxGxTranslatorSet(int); extern "C" int rlnxGxTranslatorOn(); // RL-NX: Stage71 saved request, restart applies ownership.
extern "C" void rlnxGxPreparedSet(int); extern "C" int rlnxGxPreparedOn(); // RL-NX: Stage69.
extern "C" void rlnxGxDecodedSet(int); extern "C" int rlnxGxDecodedOn(); // RL-NX: Stage 67.
extern "C" void rlnxFifoLightBlockSet(int); extern "C" int rlnxFifoLightBlockOn(); // RL-NX: Stage 64.
extern "C" void rlnxLightCacheSet(int); extern "C" int rlnxLightCacheOn();
enum Row { kFrameRate = 0, kStatsLog, kProfiler, kPerfLog, kGpuTiming, kGxThread, kGpThread, kAudioThread, kFastPipe, kGpRaw, kFrameOverlap, kNativeMtx, kVmCensus, kNativeMovie, kCpLag, kHdTextures, kAsyncVblank, kDspFast, kDspThread, kInvertFlight, kRumble, kGameLog, kFmRoAlias, kFmDirtyFill, kVmCheck, kFmProbe, kStallTrace, kBridgeTiming, kFmVmAlias, kVertexLayoutCache, kTexJobs, kNativeGx, kRegCall, kNativeCache, kVmFrame, kNativeReverb, kNativeJobs, kNativeFifo, kNativeVectors, kPsqLoop, kUniformDirect, kIndexPatterns, kTerrainTiming, kNativeTerrain, kInputOwner, kLightCache, kQps37, kQps33, kSlowLeaf, kHotMaster, kHotLights, kHotCollision, kHotCulling, kHotObjects, kHotDrawing, kHotRanks, kHotTerrain, kHotLarge, kBridgeBpFast, kFifoLightBlock, kGxDecoded, kGxPrepared, kGxTranslator, kGxScheduled, kGxMeshes, kNativeScene, kS136Detail, kUniformSplit, kQueueTiming, kQueueFast, kQueueWake, kRenderCore2, kPack, kStage138, kInvincible, kInfiniteLives, kInfiniteBombs, kSkipLogos, kSkipCutscenes, kDocked, kTechUpgrades, kRowCount, kUpdate = kRowCount, kInputRecord, kInputReplay, kResolution, kStickSensitivity, kStickDeadzone, kStickCurve, kMissionTime /* RL-NX (Stage194) */ }; // RL-NX: actions are never persisted. // RL-NX: NATIVE GX  // kUpdate is an action row (rlUpdater*), not a switch: no s_on / pref
// RL-NX (Stage194; Stage195: in Extras, for players): MISSION TIME: one choice for each version of the Tatooine training (6-10, 10-16, 16-20, 20-6 h);
// Imperial Academy Heist is the day mission in the first two, the night mission in the others. Not saved: every start is SYSTEM TIME.
struct MissionTime { int hour; const char* label; };
constexpr MissionTime kMissionTimes[] = {{-1, "SYSTEM TIME"}, {8, "MORNING 08:00"}, {12, "DAY 12:00"}, {18, "EVENING 18:00"}, {0, "NIGHT 00:00"}};
int missionTimeIndex() {
    for (int i = 0; i < int(std::size(kMissionTimes)); i++) if (kMissionTimes[i].hour == rt::clockForcedHour()) return i;
    return 0;
}
// RL-NX: Stage 146 changes presentation only. Keep row IDs and persisted keys stable.
constexpr int kGameRows[] = {kFrameRate, kInvertFlight, kRumble, kHdTextures, kDocked, /* RL-NX (Stage192) */ kGameLog, kUpdate};
// RL-NX (Stage176): cheats, skips and the stick, on a tab of their own. All off (stick: as before) until the player changes them.
constexpr int kExtraRows[] = {kInvincible, kInfiniteLives, kInfiniteBombs, kTechUpgrades, /* RL-NX (Stage193) */ kMissionTime, /* RL-NX (Stage195): from the Debug tab */ kSkipLogos, kSkipCutscenes, kStickSensitivity, kStickDeadzone, kStickCurve};
constexpr int kDebugRows[] = {kPerfLog, kProfiler, kResolution, /* RL-NX (Stage176): from the Game tab, 1280x720 wide is the default */ kUniformSplit, kQueueFast, kQueueWake, kRenderCore2, kPack, kStage138,
                              kS136Detail, kQueueTiming, kStatsLog, kGpuTiming, kGxThread, kGpThread, kAudioThread, kFastPipe, kGpRaw,
                              kFrameOverlap, kNativeMtx, kVmCensus, kNativeMovie, kCpLag, kAsyncVblank, kDspFast, kDspThread, kFmRoAlias, kFmDirtyFill, kVmCheck,
#if defined(RL_NX_FASTMEM) && !defined(RL_NX_FASTMEM_PROBE)
                              kFmProbe,  // RL-NX: hardware FM PROBE row.
                              kFmVmAlias,  // RL-NX: all paged VM aliases.
#endif
                              kVmFrame, // RL-NX: preserve pager side effects.
                              kNativeReverb, // RL-NX: whole-buffer native audio effect.
                              kNativeJobs, // RL-NX: disjoint array jobs on Cores 0/2.
                              kNativeFifo, // RL-NX: complete GX packets.
                              kNativeVectors, // RL-NX: native vector math and whole arrays.
                              kPsqLoop, // RL-NX: profiled quantized vertex loop.
                              kUniformDirect, // RL-NX: write uniforms into aligned frame storage.
                              kFifoLightBlock, // RL-NX: Stage 64 unchanged light-uniform bytes.
                              kIndexPatterns, kTerrainTiming, // RL-NX: Stage 29 independent controls.
                              kNativeTerrain, // RL-NX: Stage 30 serial native terrain advance.
                              kInputOwner, kLightCache, // RL-NX: Stage 38 independent input/lighting controls.
                              kQps37, kQps33, // RL-NX: Stage 39 independent quantized loops.
                              kHotMaster, kHotLights, // RL-NX: Stage 48 master followed by campaign groups.
                              kHotCollision, kHotCulling, kHotTerrain,
                              kHotObjects, kHotDrawing, kHotLarge, kHotRanks,
                              kSlowLeaf,  // RL-NX: Stage 40 slow-path common cases without register saves.
                              kStallTrace,  // RL-NX: stall watchdog guest and device snapshots.
                              kBridgeTiming,  // RL-NX: optional worker stage measurements.
                              kNativeScene, // RL-NX (Stage87): boot-latched native scene replacement.
                              kGxMeshes, // RL-NX: Stage75 compiled geometry work replacement.
                              kGxScheduled, // RL-NX: Stage73 typed preparation + async boundaries.
                              kGxTranslator, // RL-NX: Stage71 boot-only complete translator.
                              kGxPrepared, // RL-NX: Stage69 shared input/resource plans.
                              kGxDecoded, // RL-NX: Stage 67 decoded graphics architecture.
                              kBridgeBpFast, // RL-NX: Stage 63 common BP state path.
                              kVertexLayoutCache,  // RL-NX: cache the descriptor for each vertex format.
                              kRegCall, // RL-NX: host-register direct leaf calls.
                              kTexJobs,  // RL-NX: batched texture decoding on the helper.
#ifdef AURORA_GFX_DEKO3D
                              kNativeGx, // RL-NX: native GX command recording.
                              kNativeCache, // RL-NX: native object resolution cache.
#endif
                              kInputRecord, kInputReplay, // RL-NX: Up wraps to replay in Debug.
};
constexpr int kGameN = int(sizeof kGameRows / sizeof kGameRows[0]), kDebugN = int(sizeof kDebugRows / sizeof kDebugRows[0]);
constexpr int kExtraN = int(sizeof kExtraRows / sizeof kExtraRows[0]);
// RL-NX (Stage176): shown as GAME, EXTRAS, DEBUG. The Debug tab keeps number 1 (the replay tool reads it from the log).
enum Tab { kTabGame = 0, kTabDebug = 1, kTabExtras = 2 };
constexpr int kTabOrder[] = {kTabGame, kTabExtras, kTabDebug};
constexpr const int* tabRows(int tab) { return tab == kTabDebug ? kDebugRows : tab == kTabExtras ? kExtraRows : kGameRows; }
constexpr int tabCount(int tab) { return tab == kTabDebug ? kDebugN : tab == kTabExtras ? kExtraN : kGameN; }
constexpr bool isStickRow(int row) { return row == kStickSensitivity || row == kStickDeadzone || row == kStickCurve; }

namespace {

// The panel's state: written by the guest thread (menuDraw), read by the render worker (rl_nx_menu_draw).
std::atomic<bool> s_open{false};
std::atomic<int> s_sel{0};
std::atomic<int> s_tab{0};         // RL-NX: enum Tab
std::atomic<int> s_stick[3];       // RL-NX (Stage176): what the stick rows show: sensitivity, deadzone, curve
std::atomic<bool> s_skipping{false};  // RL-NX (Stage176): SKIPPING is shown while a cutscene runs flat out
std::atomic<bool> s_debug{false};  // RL-NX: the Debug tab is shown (R2_DEBUG_MENU=1)
std::atomic<bool> s_on[kRowCount];  // what each row shows; read back from the switch it drives (syncRows)
bool s_synced = false;              // guest thread only
bool envOn(const char* name) {
    const char* e = getenv(name);
    return e != nullptr && *e != '\0' && *e != '0';
}

#if defined(RL_NX_FASTMEM) && !defined(RL_NX_FASTMEM_PROBE)
// RL-NX: Initialize before memInit and apply live menu changes to subsequent F accesses.
void setFmProbe(bool on) {
    __atomic_store_n(&g_rlFmProbe, on, __ATOMIC_RELAXED);
    rt::logf("fastmem", "FM PROBE: %s (R2_FM_PROBE / - menu FM PROBE)",
             on ? "check the window map before F accesses" : "use hardware faults");
}
#endif

// RL-NX (Stage176): the switch a cheat or skip row drives, a setting the game code has always read (settings.h), or nullptr.
bool* extraSwitch(int row) {
    rt::settings::Settings& s = rt::settings::get();
    switch (row) {
    case kInvincible: return &s.invincible;
    case kInfiniteLives: return &s.infiniteLives;
    case kInfiniteBombs: return &s.infiniteAmmo;
    case kTechUpgrades: return &s.techUpgrades;  // RL-NX (Stage195): a setting of its own, off by default whatever the save holds
    case kSkipLogos: return &s.skipLogos;
    case kSkipCutscenes: return &s.skipCutscenes;
    default: return nullptr;
    }
}

// RL-NX (Stage176): what the stick rows show, from the settings input.cpp reads
void syncStick() {
    const rt::settings::Settings& s = rt::settings::get();
    s_stick[0].store(s.stickSensitivity, std::memory_order_relaxed);
    s_stick[1].store(s.stickDeadzone, std::memory_order_relaxed);
    s_stick[2].store(int(s.stickCurve), std::memory_order_relaxed);
}

// Each row starts from the state its switch is really in: the counter from R2_FPS (on unless 0), the stats
// lines from R2_STATS, the profiler from rlProfEnabled() (settings.ini profiler=1 or R2_PROFILE). The old
// panel started every row at OFF, so the first A on a card with R2_STATS=1 "turned on" what was already on.
void syncRows() {
    for (int row = kInvincible; row <= kSkipCutscenes; ++row) s_on[row].store(*extraSwitch(row), std::memory_order_relaxed);  // RL-NX (Stage176)
    s_on[kTechUpgrades].store(*extraSwitch(kTechUpgrades), std::memory_order_relaxed);  // RL-NX (Stage195)
    syncStick();
    s_on[kFrameRate].store(swdk::overlay_fps_enabled(), std::memory_order_relaxed);
    s_on[kStatsLog].store(envOn("R2_STATS"), std::memory_order_relaxed);
    s_on[kProfiler].store(rlProfEnabled() != 0, std::memory_order_relaxed);
    s_on[kPerfLog].store(rlPmEnabled() != 0, std::memory_order_relaxed);        // RL-NX
    for(int i=0;i<s136::FlagCount;++i)
        s_on[kS136Detail+i].store(s136::on(s136::Flag(i)),std::memory_order_relaxed);
    s_on[kGpuTiming].store(rlnxGpuTimingEnabled() != 0, std::memory_order_relaxed);
    s_on[kGxThread].store(bridgeThreadOn(), std::memory_order_relaxed);  // RL-NX (9.53)
    s_on[kGpThread].store(gpThreadOn(), std::memory_order_relaxed);      // RL-NX (9.57)
    s_on[kAudioThread].store(rt::audio::threaded(), std::memory_order_relaxed);  // RL-NX (9.57)
    s_on[kFastPipe].store(rt::gxFastPipe(), std::memory_order_relaxed);         // RL-NX (Stage 4)
    s_on[kGpRaw].store(gpRawOn(), std::memory_order_relaxed);                   // RL-NX (Stage 6)
    s_on[kFrameOverlap].store(aurora_frame_overlap(), std::memory_order_relaxed);  // RL-NX (Stage 7)
    s_on[kNativeMtx].store(rt::nativeMtxOn(), std::memory_order_relaxed);         // RL-NX (Stage 9)
    s_on[kVmCensus].store(rt::vmCensusOn(), std::memory_order_relaxed);           // RL-NX (Stage 9)
    s_on[kNativeMovie].store(rt::nativeMovieOn(), std::memory_order_relaxed);     // RL-NX (Stage 10)
    s_on[kCpLag].store(cpLagOn(), std::memory_order_relaxed);                     // RL-NX (Stage 11)
    s_on[kHdTextures].store(hdTexturesOn(), std::memory_order_relaxed);           // RL-NX (Stage 12)
    s_on[kDocked].store(docked1080On(), std::memory_order_relaxed);               // RL-NX (Stage192)
    s_on[kAsyncVblank].store(asyncVblankOn(), std::memory_order_relaxed);         // RL-NX (audit 2026-11-27)
    s_on[kDspFast].store(rt::musyxFastOn(), std::memory_order_relaxed);           // RL-NX (audit 2026-11-27)
    s_on[kDspThread].store(rt::musyxDspThreadOn(), std::memory_order_relaxed);    // RL-NX (Stage 13)
    s_on[kInvertFlight].store(rt::input::invertFlightOn(), std::memory_order_relaxed);  // RL-NX (2026-11-27)
    s_on[kRumble].store(rt::input::rumbleOn(), std::memory_order_relaxed);
    s_on[kGameLog].store(rl_log_extra_on != 0, std::memory_order_relaxed);
    s_on[kFmVmAlias].store(rt::fmVmAliasOn(), std::memory_order_relaxed);  // RL-NX:
    s_on[kFmRoAlias].store(rt::fmRoAliasOn(), std::memory_order_relaxed);  // RL-NX (Stage 16c)
    s_on[kFmDirtyFill].store(rt::fmDirtyFillOn(), std::memory_order_relaxed);  // RL-NX (Stage 16g)
    s_on[kRegCall].store(__atomic_load_n(&rt::g_regCallEnabled, __ATOMIC_RELAXED), std::memory_order_relaxed); // RL-NX:
    s_on[kTexJobs].store(rlnxTexJobsEnabled(), std::memory_order_relaxed);  // RL-NX:
#ifdef AURORA_GFX_DEKO3D
    s_on[kNativeCache].store(aurora_native_cache(), std::memory_order_relaxed); // RL-NX:
    s_on[kNativeGx].store(aurora_direct_renderer(), std::memory_order_relaxed); // RL-NX: read effective state.
#endif
    s_on[kVertexLayoutCache].store(rt::gfx::vertexLayoutCacheOn(), std::memory_order_relaxed);  // RL-NX:
    s_on[kNativeScene].store(rlnxNativeSceneOn()!=0,std::memory_order_relaxed); // RL-NX (Stage87).
    s_on[kGxMeshes].store(rlnxGxMeshesOn()!=0,std::memory_order_relaxed); // RL-NX: Stage75.
    s_on[kGxScheduled].store(rlnxGxScheduledOn()!=0,std::memory_order_relaxed); // RL-NX: Stage73.
    s_on[kGxTranslator].store(rlnxGxTranslatorOn()!=0,std::memory_order_relaxed); // RL-NX: Stage71 requested next-boot mode.
    s_on[kGxPrepared].store(rlnxGxPreparedOn()!=0,std::memory_order_relaxed); // RL-NX: Stage69.
    s_on[kGxDecoded].store(rlnxGxDecodedOn()!=0,std::memory_order_relaxed); // RL-NX: Stage 67.
    s_on[kBridgeBpFast].store(bridgeBpFastOn(),std::memory_order_relaxed); // RL-NX: Stage 63.
    s_on[kBridgeTiming].store(rt::gfx::bridgeTimingOn(), std::memory_order_relaxed);  // RL-NX:
    s_on[kStallTrace].store(rt::stallTraceOn(), std::memory_order_relaxed);  // RL-NX:
    s_on[kInputOwner].store(rlnxInputOwnerOn()!=0,std::memory_order_relaxed); // RL-NX:
    s_on[kFifoLightBlock].store(rlnxFifoLightBlockOn()!=0,std::memory_order_relaxed); // RL-NX: Stage 64.
    s_on[kLightCache].store(rlnxLightCacheOn()!=0,std::memory_order_relaxed); // RL-NX:
    s_on[kIndexPatterns].store(rlnxIndexPatternsOn()!=0,std::memory_order_relaxed); // RL-NX:
    s_on[kNativeTerrain].store(rlnxNativeTerrainOn()!=0,std::memory_order_relaxed); // RL-NX:
    s_on[kTerrainTiming].store(rlnxTerrainTimingOn()!=0,std::memory_order_relaxed); // RL-NX:
    s_on[kUniformDirect].store(rlnxUniformDirectOn()!=0,std::memory_order_relaxed); // RL-NX:
    s_on[kQps37].store(rt::psq37On(),std::memory_order_relaxed); // RL-NX:
    s_on[kQps33].store(rt::psq33On(),std::memory_order_relaxed); // RL-NX:
    s_on[kHotRanks].store(rt::hotRanksOn()); // RL-NX: Stage 48.
    s_on[kHotTerrain].store(rt::hotTerrainOn());s_on[kHotLarge].store(rt::hotLargeOn());
    s_on[kHotDrawing].store(rt::hotDrawingOn()); // RL-NX: Stage 46.
    s_on[kHotObjects].store(rt::hotObjectsOn()); // RL-NX: Stage 45.
    s_on[kHotCulling].store(rt::hotCullingOn()); // RL-NX: Stage 43.
    s_on[kHotCollision].store(rt::hotCollisionOn()); // RL-NX: Stage 42.
    s_on[kHotMaster].store(rt::hotMasterOn()); // RL-NX: Stage 41.
    s_on[kHotLights].store(rt::hotLightsOn());
    s_on[kSlowLeaf].store(rt::slowLeafOn(),std::memory_order_relaxed); // RL-NX: Stage 40.
    s_on[kPsqLoop].store(rt::psqLoopOn(),std::memory_order_relaxed); // RL-NX:
    s_on[kNativeVectors].store(rt::nativeVectorsOn(),std::memory_order_relaxed); // RL-NX:
    s_on[kNativeFifo].store(rt::nativeFifoOn(),std::memory_order_relaxed); // RL-NX:
    s_on[kNativeJobs].store(rlnxNativeJobsEnabled(),std::memory_order_relaxed); // RL-NX:
    s_on[kNativeReverb].store(rt::nativeReverbOn(), std::memory_order_relaxed); // RL-NX:
    s_on[kVmFrame].store(rt::vmFrameOn(), std::memory_order_relaxed); // RL-NX:
    s_on[kVmCheck].store(rt::vmCheckOn(), std::memory_order_relaxed);  // RL-NX (Stage 16h)
#if defined(RL_NX_FASTMEM) && !defined(RL_NX_FASTMEM_PROBE)
    s_on[kFmProbe].store(__atomic_load_n(&g_rlFmProbe, __ATOMIC_RELAXED), std::memory_order_relaxed);  // RL-NX:
#endif
}

// RL-NX: saved rows. Every switch of a row writes all rows into config/settings.cfg (the file also holds any other R2_* lines, kept as written),
// under the names that set their start state (R2_FPS=1 ...); the next boot reads it (loadOptions, then menuLoadPrefs, from
// main_switch.cpp), so what the panel showed when the game closed is how it starts.
// Delete it to go back to the defaults. PROFILER has no plain form without a time limit
// (R2_PROFILE=<seconds>), so it is saved as R2_PROFILER and switched on from boot by menuApplyBootPrefs.
constexpr const char* kPrefKeys[kRowCount] = {"R2_FPS", "R2_STATS", "R2_PROFILER", "R2_PERFLOG", "R2_GPU_TIMING",
                                              "R2_BRIDGE_THREAD", "R2_GP_THREAD", "R2_AUDIO_THREAD", "R2_FAST_PIPE", "R2_GP_RAW", "R2_FRAME_OVERLAP", "R2_NATIVE_MTX", "R2_VM_CENSUS", "R2_NATIVE_MOVIE", "R2_CP_LAG", "R2_HD_TEXTURES", "R2_ASYNC_VBLANK", "R2_DSP_FAST", "R2_DSP_THREAD", "R2_INVERT_FLIGHT", "R2_RUMBLE", "R2_GAME_LOG", "R2_FM_RO_ALIAS", "R2_FM_DIRTY_FILL", "R2_VM_CHECK", "R2_FM_PROBE", "R2_STALL_TRACE", "R2_BRIDGE_TIMING", "R2_FM_VM_ALIAS", "R2_VTX_LAYOUT_CACHE", "R2_TEX_JOBS", "R2_NATIVE_GX", "R2_REGCALL", "R2_NATIVE_CACHE", "R2_VM_FRAME", "R2_NATIVE_REVERB", "R2_NATIVE_JOBS", "R2_NATIVE_FIFO", "R2_NATIVE_VECTORS", "R2_QPS_LOOP", "R2_UNIFORM_DIRECT", "R2_INDEX_PATTERNS", "R2_TERRAIN_TIMING", "R2_NATIVE_TERRAIN", "R2_INPUT_OWNER", "R2_LIGHT_CACHE", "R2_QPS_37DC", "R2_QPS_33C4", "R2_SLOW_LEAF", "R2_HOT_NATIVES", "R2_HOT_LIGHTS", "R2_HOT_COLLISION", "R2_HOT_CULLING", "R2_HOT_OBJECTS", "R2_HOT_DRAWING", "R2_HOT_RANKS", "R2_HOT_TERRAIN", "R2_HOT_LARGE", "R2_BRIDGE_BP_FAST", "R2_FIFO_LIGHT_BLOCK", "R2_GX_DECODED", "R2_GX_PREPARED", "R2_GX_TRANSLATOR", "R2_GX_SCHEDULED", "R2_GX_MESHES", "R2_NATIVE_SCENE", "R2_136_DETAIL", "R2_136_SPLIT", "R2_136_QUEUE", "R2_136_FAST", "R2_136_WAKE", "R2_136_CORE2", "R2_137_PACK", "R2_STAGE138", "R2_INVINCIBLE", "R2_INFINITE_LIVES", "R2_INFINITE_BOMBS", "R2_SKIP_LOGOS", "R2_SKIP_CUTSCENES", "R2_DOCKED_1080", "R2_TECH_UPGRADES"}; // RL-NX: // RL-NX: REG CALL preference // RL-NX: NATIVE GX preference  // RL-NX (Stage 16c): R2_FM_RO_ALIAS; (2026-11-27): R2_HD_LIMIT row removed (an old menu.cfg line is ignored)
constexpr const char* kPrefDir = "sdmc:/switch/RogueLeader-NX/config";
constexpr const char* kPrefPath = "sdmc:/switch/RogueLeader-NX/config/settings.cfg";  // RL-NX (2026-11-27): was menu.cfg; boot.cfg is gone, this is the only options file
constexpr const char* kPrefTmp = "sdmc:/switch/RogueLeader-NX/config/settings.cfg.tmp";
int s_bootPref[kRowCount];  // -1: not in the file

void savePrefs() {
    mkdir(kPrefDir, 0777);
    // RL-NX (2026-11-27): every line of the file that is not a menu row (R2_DEBUG_MENU, diagnostics, comments the user
    // wrote) is read first and written back unchanged; the rows follow, so switching a row never loses a hand edit.
    std::string keep;
    if (FILE* in = fopen(kPrefPath, "r")) {
        char line[512];
        while (fgets(line, sizeof line, in)) {
            if (strncmp(line, "# RL-NX - settings", 18) == 0) continue;  // our header, rewritten below
            const char* eq = strchr(line, '=');
            bool row = false;
            if (eq && line[0] != '#')
                for (int i = 0; i < kRowCount && !row; i++) row = strlen(kPrefKeys[i]) == size_t(eq - line) && strncmp(line, kPrefKeys[i], eq - line) == 0;
            // RL-NX (136C): discard only the five retired experiment keys.
            static constexpr const char* retired[] = {"R2_136_WINDOW", "R2_136_TEX", "R2_136_LAYOUT", "R2_136_INDEX", "R2_136_DRAW"};
            if (eq && !row) for (auto key : retired)
                if (strlen(key) == size_t(eq - line) && !strncmp(line,key,eq-line)) { row=true; break; }
            if (eq && !strncmp(line, "R2_RESOLUTION=", 14)) row = true;  // RL-NX (Stage170): written below, by name
            if (eq) for (const char* key : {"R2_STICK_SENSITIVITY", "R2_STICK_DEADZONE", "R2_STICK_CURVE"})  // RL-NX (Stage176): as above
                if (strlen(key) == size_t(eq - line) && !strncmp(line, key, eq - line)) row = true;
            if (!row) keep += line;
        }
        fclose(in);
    }
    FILE* f = fopen(kPrefTmp, "w");
    if (!f) {
        rt::logf("menu", "perf: could not write %s", kPrefTmp);
        return;
    }
    fprintf(f, "# RL-NX - settings. The - menu rows are written by the game whenever one is switched; other R2_* lines are kept as written.\n");
    // RL-NX (Stage188): the built-in switches are written only while the Debug tab is shown
    const bool debug = envOn("R2_DEBUG_MENU");
    for (int i = 0; i < kRowCount; i++) if (debug || rlnx::settings_repair::playerRow(kPrefKeys[i])) fprintf(f, "%s=%d\n", kPrefKeys[i], s_on[i].load(std::memory_order_relaxed) ? 1 : 0);
    fprintf(f, "R2_RESOLUTION=%s\n", rlnx::resolution::kOptions[resolutionIndex()].key);  // RL-NX (Stage170)
    {  // RL-NX (Stage176)
        const rt::settings::Settings& s = rt::settings::get();
        fprintf(f, "R2_STICK_SENSITIVITY=%d\nR2_STICK_DEADZONE=%d\nR2_STICK_CURVE=%s\n", s.stickSensitivity, s.stickDeadzone,
                rlnx::stick::kCurveKeys[int(s.stickCurve)]);
    }
    if (!keep.empty()) {
        fputs(keep.c_str(), f);
        if (keep.back() != '\n') fputc('\n', f);
    }
    fclose(f);
    remove(kPrefPath);  // Horizon's rename does not replace an existing file
    if (rename(kPrefTmp, kPrefPath) != 0) rt::logf("menu", "perf: could not save %s", kPrefPath);
    // the env-backed rows: keep the environment in step so syncRows (which reads R2_STATS) shows the truth
    setenv("R2_STATS", s_on[kStatsLog].load(std::memory_order_relaxed) ? "1" : "0", 1);
}

void apply(int row, bool on) {
    switch (row) {
    case kInvincible: case kInfiniteLives: case kInfiniteBombs: case kTechUpgrades: case kSkipLogos: case kSkipCutscenes:  // RL-NX (Stage176): at once
        *extraSwitch(row) = on;
        break;
    case kQps37: rt::setPsq37(on); break; // RL-NX:
    case kQps33: rt::setPsq33(on); break; // RL-NX:
    case kHotRanks: rt::setHotRanks(on); break; // RL-NX: Stage 48.
    case kHotTerrain: rt::setHotTerrain(on); break;
    case kHotLarge: rt::setHotLarge(on); break;
    case kHotDrawing: rt::setHotDrawing(on); break; // RL-NX: Stage 46.
    case kHotObjects: rt::setHotObjects(on); break; // RL-NX: Stage 45.
    case kHotCulling: rt::setHotCulling(on); break; // RL-NX: Stage 43.
    case kHotCollision: rt::setHotCollision(on); break; // RL-NX: Stage 42.
    case kHotMaster: rt::setHotMaster(on); break; // RL-NX: Stage 41.
    case kHotLights: rt::setHotLights(on); break;
    case kSlowLeaf: rt::setSlowLeaf(on); break; // RL-NX: Stage 40.
    case kInputOwner: rlnxInputOwnerSet(on); break; // RL-NX: no drain or ownership of guest fibers changes.
    case kFifoLightBlock: rlnxFifoLightBlockSet(on); break; // RL-NX: Stage 64.
    case kLightCache: rlnxLightCacheSet(on); break; // RL-NX: live FIFO cache control.
    case kFrameRate: swdk::overlay_fps_set(on); break;
    case kStatsLog: setStatsEnabled(on); break;  // gx_bridge's per-frame counters
    case kProfiler: rlProfSetEnabled(on ? 1 : 0); break;
    case kPerfLog: rlPmSetEnabled(on ? 1 : 0); break;      // RL-NX: the 1 s [pm] lines and [hitch] lines
    case kS136Detail: case kUniformSplit: case kQueueTiming: case kQueueFast: case kQueueWake: case kRenderCore2: case kPack: case kStage138:
        s136::flags[row-kS136Detail].store(on,std::memory_order_relaxed);
        if (row==kRenderCore2) s136::applyRenderCore();
        if (row>=kQueueFast && row<=kRenderCore2) s136::notifyWorker();
        rt::logf("menu","%s=%d",kPrefKeys[row],int(on));
        break;
    case kGpuTiming: rlnxGpuTimingSet(on ? 1 : 0); break;  // RL-NX: per-pass GPU timestamps
    case kGxThread: setBridgeThread(on); break;            // RL-NX (9.53): takes effect at the next vblank
    case kGpThread: setGpThread(on); break;                // RL-NX (9.57): also at the next vblank
    case kAudioThread: rt::audio::setThreaded(on); break;  // RL-NX (9.57): at the next audio block
    case kFastPipe: rt::gxSetFastPipe(on); break;          // RL-NX (Stage 4): at once (this runs on the game thread)
    case kGpRaw: setGpRaw(on); break;                      // RL-NX (Stage 6): at the next vblank
    case kFrameOverlap: aurora_set_frame_overlap(on); break;  // RL-NX (Stage 7): at the next frame end
    case kNativeMtx: rt::setNativeMtx(on); break;             // RL-NX (Stage 9): at the next call
    case kVmCensus: rt::vmCensusSet(on); break;               // RL-NX (Stage 9)
    case kNativeMovie: rt::setNativeMovie(on); break;         // RL-NX (Stage 10): at the next frame
    case kCpLag: setCpLag(on); break;                         // RL-NX (Stage 11): at the next vblank
    case kHdTextures: setHdTextures(on); break;               // RL-NX (Stage 12): at the next vblank
    case kDocked: setDocked1080(on); break;                   // RL-NX (Stage192): half a second later
    case kAsyncVblank: setAsyncVblank(on); break;             // RL-NX (audit 2026-11-27): at the next vblank
    case kInvertFlight: rt::input::setInvertFlight(on); break;   // RL-NX (2026-11-27): at once
    case kRumble: rt::input::setRumbleOn(on); break;             // RL-NX (2026-11-27): at once (off also stops a running rumble)
    case kGameLog: rl_log_set_extra(on ? 1 : 0); break;          // RL-NX (2026-11-27): extra detail in logs/log.txt for bug reports
    case kDspFast: rt::musyxSetFast(on); break;               // RL-NX (audit 2026-11-27): at the next DSP list
    case kDspThread: rt::musyxSetDspThread(on); break;        // RL-NX (Stage 13): at the next DSP list
    case kFmVmAlias: rt::setFmVmAlias(on); break;  // RL-NX: next vblank.
    case kFmRoAlias: rt::setFmRoAlias(on); break;             // RL-NX (Stage 16c): at the next vblank (FASTMEM builds only)
    case kFmDirtyFill: rt::setFmDirtyFill(on); break;         // RL-NX (Stage 16g): at the next vblank (FASTMEM builds only)
#ifdef AURORA_GFX_DEKO3D
    case kNativeCache: aurora_set_native_cache(on); break; // RL-NX:
    case kNativeGx: aurora_set_direct_renderer(on); break; // RL-NX: effective on the next pass.
#endif
    case kRegCall: rt::setRegCall(on); break; // RL-NX:
    case kTexJobs:  // RL-NX: store the effective setting if creation failed or the run is deterministic.
        rlnxTexJobsSet(on);
        on = rlnxTexJobsEnabled();
        break;
    case kVertexLayoutCache: rt::gfx::setVertexLayoutCache(on); break;  // RL-NX:
    case kNativeScene: rlnxNativeSceneSet(on);rt::logf("menu","NATIVE SCENE saved; restart to apply");break; // RL-NX (Stage87).
    case kGxMeshes: rlnxGxMeshesSet(on);break; // RL-NX: Stage75 admission changes preserve queued leases.
    case kGxScheduled: rlnxGxScheduledSet(on);rt::logf("menu","GX SCHEDULED saved; restart to apply");break; // RL-NX: Stage73.
    case kGxTranslator: rlnxGxTranslatorSet(on);rt::logf("menu","GX TRANSLATOR saved; restart to apply");break; // RL-NX: Stage71.
    case kGxPrepared: rlnxGxPreparedSet(on); break; // RL-NX: Stage69.
    case kGxDecoded: rlnxGxDecodedSet(on); break; // RL-NX: Stage 67.
    case kBridgeBpFast: setBridgeBpFast(on); break; // RL-NX: Stage 63.
    case kBridgeTiming: rt::gfx::setBridgeTiming(on); break;  // RL-NX:
    case kStallTrace: rt::setStallTrace(on); break;  // RL-NX: capture only when the watchdog fires.
    case kIndexPatterns: rlnxIndexPatternsSet(on); break; // RL-NX:
    case kNativeTerrain: rlnxNativeTerrainSet(on); break; // RL-NX:
    case kTerrainTiming: rlnxTerrainTimingSet(on); break; // RL-NX:
    case kUniformDirect: rlnxUniformDirectSet(on); break; // RL-NX:
    case kPsqLoop: rt::setPsqLoop(on); break; // RL-NX:
    case kNativeVectors: rt::setNativeVectors(on); break; // RL-NX:
    case kNativeFifo: rt::setNativeFifo(on); break; // RL-NX:
    case kNativeJobs: rlnxNativeJobsSet(on); on=rlnxNativeJobsEnabled(); break; // RL-NX:
    case kNativeReverb: rt::setNativeReverb(on); break; // RL-NX:
    case kVmFrame: rt::setVmFrame(on); break; // RL-NX:
    case kVmCheck: rt::setVmCheck(on); break;                 // RL-NX (Stage 16h): from the next vblank
#if defined(RL_NX_FASTMEM) && !defined(RL_NX_FASTMEM_PROBE)
    case kFmProbe: setFmProbe(on); break;  // RL-NX: hardware exception versus explicit window-map check.
#endif
    default: return;
    }
    s_on[row].store(on, std::memory_order_relaxed);
    savePrefs();  // RL-NX: remembered for the next boot (config/settings.cfg)
    static const char* const kLogNames[kRowCount] = {"frame rate", "stats lines", "profiler", "perf log", "gpu timing", "gx thread", "gp thread", "audio thread", "fast pipe", "gp raw", "frame overlap", "native mtx", "vm census", "native movie", "cp lag", "hd textures", "async vblank", "dsp fast", "dsp thread", "invert flight", "rumble", "game logging", "fm ro alias", "fm dirty fill", "vm check", "fm probe", "stall trace", "bridge timing", "fm vm alias",
        "vertex layout cache", "tex jobs", "native gx", "reg call", "native cache", "vm frame", "native reverb", "native jobs", "native fifo", "native vectors", "qps loop", "uniform direct", "index patterns", "terrain timing", "native terrain", "input owner", "light cache", "qps 37dc", "qps 33c4", "slow leaf", "hot natives", "hot lights", "hot collision", "hot culling", "hot objects", "hot drawing", "hot ranks", "hot terrain", "hot large", "bridge bp fast", "fifo light block", "gx decoded", "gx prepared", "gx translator", "gx scheduled", "gx meshes", "native scene", "136 detail", "ubo split", "queue timing", "queue fast", "queue wake", "render core2", "optimization pack", "stage 142", "invincible", "infinite lives", "infinite bombs", "skip logos", "skip cutscenes", "docked 1080p", "all tech upgrades"}; // RL-NX: // RL-NX: // RL-NX: complete the row log names through NATIVE GX.  // RL-NX (Stage 16c): fm ro alias  // RL-NX (Stage 12)  // RL-NX (Stage 11)  // RL-NX (Stage 10)  // RL-NX (Stage 9)  // RL-NX (Stage 7)  // RL-NX (Stage 6); cpu boost removed
    rt::logf("menu", "perf: %s %s", kLogNames[row], on ? "on" : "off");
}

// RL-NX (Stage176): a stick row moved one step (settings input.cpp reads at its next poll)
void changeStick(int row, int dir, bool wrap) {
    using namespace rlnx::stick;
    rt::settings::Settings& s = rt::settings::get();
    if (row == kStickSensitivity) s.stickSensitivity = step(kSensitivity, s.stickSensitivity, dir, wrap);
    else if (row == kStickDeadzone) s.stickDeadzone = s.cStickDeadzone = step(kDeadzone, s.stickDeadzone, dir, wrap);
    else s.stickCurve = rt::settings::StickCurve((int(s.stickCurve) + dir + kCurveCount) % kCurveCount);
    syncStick();
    savePrefs();
    rt::logf("menu", "stick: sensitivity %d deadzone %d curve %s", s.stickSensitivity, s.stickDeadzone, kCurveKeys[int(s.stickCurve)]);
}

// One frame of input: a Minus tap toggles the panel, up/down move, A switches the row; left/right or L/R change tab - only while the panel is open, so the controller is the game's again the moment it closes.
void pollPad() {
    if (hotkeys::padEdge(hotkeys::PadMinus)) {
        const bool open = !s_open.load(std::memory_order_relaxed);
        if (open) syncRows();  // the profiler may have been switched elsewhere (settings, R2_PROFILE expiry)
        s_sel.store(0, std::memory_order_relaxed);
        s_tab.store(0, std::memory_order_relaxed);
        s_open.store(open, std::memory_order_relaxed);
        rt::logf("menu", "perf: panel %s", open ? "open" : "closed");
    }
    // Presses made while the panel is closed are consumed here too, so none fires on the frame it opens.
    const bool up = hotkeys::padEdge(hotkeys::PadUp), down = hotkeys::padEdge(hotkeys::PadDown);
    const bool sw = hotkeys::padEdge(hotkeys::PadA);
    // RL-NX (Stage176): three tabs, so left and right are different directions; on a stick row they change its value
    const bool left = hotkeys::padEdge(hotkeys::PadLeft), right = hotkeys::padEdge(hotkeys::PadRight);
    const bool tabL = hotkeys::padEdge(hotkeys::PadL), tabR = hotkeys::padEdge(hotkeys::PadR);
    if (!s_open.load(std::memory_order_relaxed)) return;
    int tab = s_tab.load(std::memory_order_relaxed);
    const int here = tabRows(tab)[s_sel.load(std::memory_order_relaxed) % tabCount(tab)];
    if (isStickRow(here) && left != right) {
        changeStick(here, right ? 1 : -1, false);
        return;
    }
    if (const int dir = int(right || tabR) - int(left || tabL); dir != 0) {
        const int shown = s_debug.load(std::memory_order_relaxed) ? 3 : 2;
        int at = 0;
        while (at < shown - 1 && kTabOrder[at] != tab) ++at;
        tab = kTabOrder[(at + dir + shown) % shown];
        s_tab.store(tab, std::memory_order_relaxed);
        s_sel.store(0, std::memory_order_relaxed);
        return;
    }
    const int n = tabCount(tab);
    const int* rows = tabRows(tab);
    int sel = s_sel.load(std::memory_order_relaxed);
    if (sel >= n) sel = 0;
    if (up) sel = (sel + n - 1) % n;
    if (down) sel = (sel + 1) % n;
    // RL-NX: let remote replay confirm the actual selection before sending A.
    if (up || down) rt::logf("menu", "navigation tab=%d replay=%d", tab, int(rows[sel] == kInputReplay));
    s_sel.store(sel, std::memory_order_relaxed);
    if (sw) {
        if (rows[sel] == kUpdate) rlUpdaterActivate();  // RL-NX: check / download / install + restart, one step a press
        else if (rows[sel] == kResolution) {  // RL-NX (Stage170): A steps through the list; saved at once, applied shortly after
            setResolution((resolutionIndex() + 1) % rlnx::resolution::kCount);
            savePrefs();
            rt::logf("menu", "resolution %s", rlnx::resolution::kOptions[resolutionIndex()].key);
        }
        else if (rows[sel] == kMissionTime) {  // RL-NX (Stage194): A steps through the times
            rt::clockForceHour(kMissionTimes[(missionTimeIndex() + 1) % std::size(kMissionTimes)].hour);
            rt::logf("menu", "mission time %s", kMissionTimes[missionTimeIndex()].label);
        }
        else if (isStickRow(rows[sel])) changeStick(rows[sel], 1, true);  // RL-NX (Stage176): A goes round
        else if (rows[sel] == kInputRecord || rows[sel] == kInputReplay)
            rt::input::tapeAction(rows[sel] == kInputReplay); // RL-NX: guest thread, while menu is open.
        else apply(rows[sel], !s_on[rows[sel]].load(std::memory_order_relaxed));
    }
}

}  // namespace

// (gx_bridge.h) once per game frame, on the guest thread, inside the frame: the panel's input
void menuDraw() {
    if (!s_synced) {
        s_synced = true;
        rlnxClockInit();  // RL-NX: GPU 460.8 MHz handheld profile, always on (replaces CPU BOOST); restored at exit
        syncRows();
        s_debug.store(envOn("R2_DEBUG_MENU"), std::memory_order_relaxed);  // RL-NX (2026-11-27): shows the Debug tab
        // RL-NX: R2_MENU_OPEN=1 opens the panel on the first frame, so an automated run can prove the panel's
        // drawing path without a hand on the controller. Read here, not at static initialisation: boot.cfg is
        // put into the environment after static constructors run, so the old file-scope read never saw it.
        if (envOn("R2_MENU_OPEN")) {
            s_open.store(true, std::memory_order_relaxed);  // R2_MENU_OPEN=1 (first frame only)
            rt::logf("menu", "perf: panel open at start (R2_MENU_OPEN)");
        }
    }
    pollPad();
    s_skipping.store(rt::cinematicSkip(), std::memory_order_relaxed);  // RL-NX (Stage176)
}

// (gx_bridge.h) input.cpp and hotkeys.cpp ask this: while the panel is open the game must not see the pad
bool menuOpen() { return s_open.load(std::memory_order_relaxed); }

// RL-NX: config/settings.cfg (see savePrefs). At boot, right after boot.cfg: each saved row goes into the environment
// under the name that sets its start state, so every switch starts where the panel left it.
void menuLoadPrefs() {
    for (int& v : s_bootPref) v = -1;
    FILE* f = fopen(kPrefPath, "r");
    if (!f) return;
    char line[128], used[256] = {};
    const bool debug = envOn("R2_DEBUG_MENU");  // RL-NX (Stage188): loadOptions has set it from the same file
    while (fgets(line, sizeof line, f)) {
        char* eq = strchr(line, '=');
        if (line[0] == '#' || !eq) continue;
        *eq = '\0';
        const int v = atoi(eq + 1) != 0 ? 1 : 0;
        if (strcmp(line, "R2_DEBUG_MENU") == 0) setenv(line, v ? "1" : "0", 1);  // RL-NX: the Debug tab stays shown
        for (int i = 0; i < kRowCount; i++) {
            if (strcmp(line, kPrefKeys[i]) != 0) continue;
            if (!debug && !rlnx::settings_repair::playerRow(kPrefKeys[i])) continue;  // RL-NX (Stage188): built in
            s_bootPref[i] = v;
            if (i != kProfiler) setenv(kPrefKeys[i], v ? "1" : "0", 1);
            const size_t n = strlen(used);
            snprintf(used + n, sizeof used - n, "%s%s=%d", n ? " " : "", kPrefKeys[i], v);
        }
    }
    fclose(f);
    rt::logf("opts", "settings.cfg (saved - menu rows): %s", used);
}

// RL-NX: the rows that are switched by a call rather than read from the environment, once their switches exist
// (main_switch.cpp, after the profiler's init).
void menuApplyBootPrefs() {
    {  // RL-NX (Stage176): the Extras tab. Off, and the stick as it always was, unless settings.cfg says otherwise
        for (int row = kInvincible; row <= kSkipCutscenes; ++row) *extraSwitch(row) = envOn(kPrefKeys[row]);
        *extraSwitch(kTechUpgrades) = envOn(kPrefKeys[kTechUpgrades]);  // RL-NX (Stage195)
        rt::settings::Settings& s = rt::settings::get();
        s.stickSensitivity = rlnx::stick::parse(rlnx::stick::kSensitivity, getenv("R2_STICK_SENSITIVITY"));
        s.stickDeadzone = s.cStickDeadzone = rlnx::stick::parse(rlnx::stick::kDeadzone, getenv("R2_STICK_DEADZONE"));
        s.stickCurve = rt::settings::StickCurve(rlnx::stick::parseCurve(getenv("R2_STICK_CURVE")));
        rt::logf("opts", "extras: invincible %d lives %d bombs %d tech upgrades %d skip logos %d cutscenes %d; stick sensitivity %d deadzone %d curve %s", s.invincible,
                 s.infiniteLives, s.infiniteAmmo, s.techUpgrades, s.skipLogos, s.skipCutscenes, s.stickSensitivity, s.stickDeadzone, rlnx::stick::kCurveKeys[int(s.stickCurve)]);
    }
    rt::setPsq37(envOn("R2_QPS_37DC")); // RL-NX: Stage 39 default off until an explicit A/B.
    rt::setPsq33(envOn("R2_QPS_33C4")); // RL-NX:
    rt::hotRanksBoot(!getenv("R2_HOT_RANKS") || envOn("R2_HOT_RANKS")); // RL-NX: Stage 48.
    rt::hotTerrainWalkBoot(); // RL-NX (Stage150): default on under HOT NATIVES, no new menu row
    rt::hotOtherGroupsBoot(!getenv("R2_HOT_TERRAIN") || envOn("R2_HOT_TERRAIN"),!getenv("R2_HOT_LARGE") || envOn("R2_HOT_LARGE"));
    rt::hotDrawingBoot(!getenv("R2_HOT_DRAWING") || envOn("R2_HOT_DRAWING")); // RL-NX: Stage 46.
    rt::hotObjectsBoot(!getenv("R2_HOT_OBJECTS") || envOn("R2_HOT_OBJECTS")); // RL-NX: Stage 45.
    rt::hotCullingBoot(!getenv("R2_HOT_CULLING") || envOn("R2_HOT_CULLING")); // RL-NX: Stage 43.
    rt::hotCollisionBoot(!getenv("R2_HOT_COLLISION") || envOn("R2_HOT_COLLISION")); // RL-NX: Stage 42.
    rt::hotNativeBoot(envOn("R2_HOT_NATIVES"), !getenv("R2_HOT_LIGHTS") || envOn("R2_HOT_LIGHTS")); // RL-NX: Stage 41.
    rt::setSlowLeaf(envOn("R2_SLOW_LEAF")); // RL-NX: Stage 40 default off until an explicit A/B.
    rlnxInputOwnerSet(envOn("R2_INPUT_OWNER")); // RL-NX: Stage 38 both off unless explicitly selected.
    rlnxNativeSceneSet(envOn("R2_NATIVE_SCENE")); // RL-NX (Stage87): default OFF until hardware acceptance.
    rlnxGxMeshesSet(envOn("R2_GX_MESHES")); // RL-NX: Stage75 defaultOFF until hardware acceptance.
    rlnxGxScheduledSet(envOn("R2_GX_SCHEDULED")); // RL-NX: Stage73 defaultOFF pending hardware.
    rlnxGxTranslatorSet(envOn("R2_GX_TRANSLATOR")); // RL-NX: Stage71 defaultOFF until device validation.
    rlnxGxPreparedSet(envOn("R2_GX_PREPARED")); // RL-NX: Stage69 defaultOFF pending hardware.
    rlnxGxDecodedSet(envOn("R2_GX_DECODED")); // RL-NX: Stage 67 default OFF pending device comparison.
    setBridgeBpFast(envOn("R2_BRIDGE_BP_FAST")); // RL-NX: Stage 63 default OFF until hardware A/B.
    // RL-NX (Stage131): Default FIFO light block and light cache ON (unless explicitly disabled in env).
    rlnxFifoLightBlockSet(!getenv("R2_FIFO_LIGHT_BLOCK") || envOn("R2_FIFO_LIGHT_BLOCK"));
    rlnxLightCacheSet(!getenv("R2_LIGHT_CACHE") || envOn("R2_LIGHT_CACHE"));
    rt::logf("opts","LIGHT CACHE %s (R2_LIGHT_CACHE / - menu LIGHT CACHE)",rlnxLightCacheOn()?"on":"off");
    rt::setStallTrace(envOn("R2_STALL_TRACE"));  // RL-NX:
    rt::gfx::setBridgeTiming(envOn("R2_BRIDGE_TIMING"));  // RL-NX:
    rt::gfx::setVertexLayoutCache(envOn("R2_VTX_LAYOUT_CACHE"));  // RL-NX:
    rt::setRegCall(envOn("R2_REGCALL")); // RL-NX: apply before guest execution.
    rlnxIndexPatternsSet(envOn("R2_INDEX_PATTERNS")); // RL-NX: both new rows default off.
    rt::logf("opts","INDEX PATTERNS %s (R2_INDEX_PATTERNS / - menu INDEX PATTERNS)",rlnxIndexPatternsOn()?"on":"off");
    rlnxNativeTerrainSet(envOn("R2_NATIVE_TERRAIN")); // RL-NX: default off, independent of timing.
    rlnxTerrainTimingSet(envOn("R2_TERRAIN_TIMING")); // RL-NX:
    // RL-NX (Stage131): Default direct uniform write ON to eliminate 2.5 KB/draw double-copy.
    rlnxUniformDirectSet(!getenv("R2_UNIFORM_DIRECT") || envOn("R2_UNIFORM_DIRECT"));
    rt::logf("opts","UNIFORM DIRECT %s (R2_UNIFORM_DIRECT / - menu UNIFORM DIRECT)",rlnxUniformDirectOn()?"on":"off");
    rt::setPsqLoop(envOn("R2_QPS_LOOP")); // RL-NX: default off, saved Debug control.
    rt::setNativeVectors(envOn("R2_NATIVE_VECTORS")); // RL-NX: honor console boot settings.
    rt::setNativeFifo(envOn("R2_NATIVE_FIFO")); // RL-NX: boot even when the menu is inaccessible.
    rt::setNativeReverb(envOn("R2_NATIVE_REVERB")); // RL-NX: saved preference before any guest callback.
    rlnxNativeJobsSet(envOn("R2_NATIVE_JOBS")); // RL-NX: runtime may refuse unsafe diagnostic modes.
    rlnxTexJobsSet(envOn("R2_TEX_JOBS"));  // RL-NX:
#ifdef AURORA_GFX_DEKO3D
    aurora_set_native_cache(envOn("R2_NATIVE_CACHE")); // RL-NX:
    aurora_set_direct_renderer(envOn("R2_NATIVE_GX")); // RL-NX: use the persisted startup setting.
#endif
#if defined(RL_NX_FASTMEM) && !defined(RL_NX_FASTMEM_PROBE)
    setFmProbe(envOn("R2_FM_PROBE"));  // RL-NX: effective before memInit, even if the menu is unavailable.
    (void)rt::fmVmAliasOn();  // RL-NX: read the saved VM alias policy before guest execution.
#endif
    // a settings.cfg R2_PROFILE=<seconds> run is asked for on purpose: a saved OFF does not cancel it
    const char* timed = getenv("R2_PROFILE");
    if (s_bootPref[kProfiler] == 1 || (s_bootPref[kProfiler] == 0 && !(timed && *timed))) rlProfSetEnabled(s_bootPref[kProfiler]);
    if (s_bootPref[kPerfLog] >= 0) rlPmSetEnabled(s_bootPref[kPerfLog]);
    static_assert(kStage138-kS136Detail+1 == s136::FlagCount);
    for(int i=0;i<s136::FlagCount;++i) {
        const char* key=kPrefKeys[kS136Detail+i];
        // Stage137: migrate the old experiment matrix until the first new menu save.
        // Keep explicit environment overrides on machines without saved settings.
        const bool legacy=i<s136::Stage138 && s_bootPref[kPack]<0 && s_bootPref[kS136Detail+i]>=0 && !getenv("R2_137_PACK");
        const bool defaultOn=i==s136::Split || i>=s136::FastQueue;
        const bool enabled=legacy || !getenv(key) ? defaultOn : envOn(key);
        s136::flags[i].store(enabled,std::memory_order_relaxed);
        rt::logf("136","%s=%d",key,int(enabled));
    }
    if (s_bootPref[kGpuTiming] >= 0) rlnxGpuTimingSet(s_bootPref[kGpuTiming]);
    // RL-NX (Stage 7): FRAME OVERLAP is on unless settings.cfg says R2_FRAME_OVERLAP=0 (menuLoadPrefs set the env)
    if (const char* e = getenv("R2_FRAME_OVERLAP"); e && *e) aurora_set_frame_overlap(*e != '0');
    rt::logf("opts", "frame overlap: %s (R2_FRAME_OVERLAP / - menu FRAME OVERLAP)", aurora_frame_overlap() ? "on" : "off");
    // RL-NX (Stage 9): NATIVE MTX is on unless R2_NATIVE_MTX=0; VM CENSUS is off unless R2_VM_CENSUS=1
    if (const char* e = getenv("R2_NATIVE_MTX"); e && *e) rt::setNativeMtx(*e != '0');
    rt::logf("opts", "native mtx: %s (R2_NATIVE_MTX / - menu NATIVE MTX)", rt::nativeMtxOn() ? "on" : "off");
    if (const char* e = getenv("R2_VM_CENSUS"); e && *e == '1') rt::vmCensusSet(true);
    // RL-NX (2026-11-27): the Game rows. RUMBLE is on unless R2_RUMBLE=0; INVERT FLIGHT and GAME LOGGING are off unless =1
    if (const char* e = getenv("R2_RUMBLE"); e && *e == '0') rt::input::setRumbleOn(false);
    if (const char* e = getenv("R2_INVERT_FLIGHT"); e && *e && *e != '0') rt::input::setInvertFlight(true);
    if (const char* e = getenv("R2_GAME_LOG"); e && *e && *e != '0') rl_log_set_extra(1);
    // RL-NX (Stage 10): NATIVE MOVIE is on unless R2_NATIVE_MOVIE=0
    if (const char* e = getenv("R2_NATIVE_MOVIE"); e && *e) rt::setNativeMovie(*e != '0');
    rt::logf("opts", "native movie: %s (R2_NATIVE_MOVIE / - menu NATIVE MOVIE)", rt::nativeMovieOn() ? "on" : "off");
}

}  // namespace rt::gfx

// The panel, drawn into the bound swapchain image by the present path (deko/device.cpp) on the render worker.
// Returns whether it recorded anything (the caller then restores the frame's viewport). The 3x5 font is 4x6
// pixels per cell at scale 1. RL-NX (2026-11-27): the panel is centred on the screen with a double border, a
// title (and the Game / Debug tabs when Debug is shown) above, the rows, and a footer naming the buttons.
// The scale is fitted to the screen (4-5 at 720p); every text line is one draw_text, well inside the
// text pass's 768-cell budget. The panel's fills are opaque so the layered rectangles do not tint each other.
extern "C" bool rl_nx_menu_draw() {
    using namespace rt::gfx;
    if (!s_open.load(std::memory_order_relaxed)) {
        // RL-NX (Stage176): nothing else is drawn while a cutscene is skipped, so say what is going on
        if (!s_skipping.load(std::memory_order_relaxed)) return false;
        static const float kFg[4] = {1.0f, 0.85f, 0.35f, 1.0f}, kBlack[4] = {0.0f, 0.0f, 0.0f, 1.0f};
        int w = 0, h = 0;
        swdk::surface_size(&w, &h);
        if (w <= 0 || h <= 0) return false;
        const int sc = h / 120 < 3 ? 3 : h / 120;
        const char* text[1] = {"SKIPPING"};
        swdk::draw_text((w - (8 * 4 + 1) * sc) / 2, (h - 6 * sc) / 2, sc, text, 1, kFg, kBlack);
        return true;
    }
    static const float kGold[4] = {1.0f, 0.85f, 0.35f, 1.0f};
    static const float kText[4] = {0.92f, 0.95f, 1.0f, 1.0f};
    static const float kDim[4] = {0.55f, 0.60f, 0.72f, 1.0f};
    static const float kGreen[4] = {0.45f, 1.0f, 0.55f, 1.0f};
    static const float kBg[4] = {0.02f, 0.04f, 0.09f, 1.0f};
    static const float kBgRow[4] = {0.10f, 0.16f, 0.30f, 1.0f};
    static const float kLine[4] = {0.30f, 0.42f, 0.70f, 1.0f};
    static const char* const kNames[kRowCount] = {"FRAME RATE", "STATS LOG", "PROFILER", "PERF LOG", "GPU TIMING", "GX THREAD", "GP THREAD", "AUDIO THREAD", "FAST PIPE", "GP RAW", "FRAME OVERLAP", "NATIVE MTX", "VM CENSUS", "NATIVE MOVIE", "CP LAG", "HD TEXTURES", "ASYNC VBLANK", "DSP FAST", "DSP THREAD", "INVERT FLIGHT", "RUMBLE", "GAME LOGGING", "FM RO ALIAS", "FM DIRTY FILL", "VM CHECK", "FM PROBE", "STALL TRACE", "BRIDGE TIMING", "FM VM ALIAS", "VTX LAYOUT CACHE", "TEX JOBS", "NATIVE GX", "REG CALL", "NATIVE CACHE", "VM FRAME", "NATIVE REVERB", "NATIVE JOBS", "NATIVE FIFO", "NATIVE VECTORS", "QPS LOOP", "UNIFORM DIRECT", "INDEX PATTERNS", "TERRAIN TIMING", "NATIVE TERRAIN", "INPUT OWNER", "LIGHT CACHE", "QPS 37DC", "QPS 33C4", "SLOW LEAF", "HOT NATIVES", "HOT LIGHTS", "HOT COLLISION", "HOT CULLING", "HOT OBJECTS", "HOT DRAWING", "HOT RANKS", "HOT TERRAIN", "HOT LARGE", "BRIDGE BP FAST", "FIFO LIGHT BLOCK", "GX DECODED", "GX PREPARED", "GX TRANSLATOR", "GX SCHEDULED", "GX MESHES", "NATIVE SCENE", "136 DETAIL", "UBO SPLIT", "QUEUE TIMING", "QUEUE FAST", "QUEUE WAKE", "RENDER CORE2", "OPT PACK", "STAGE 142", "INVINCIBILITY", "INFINITE LIVES", "INFINITE BOMBS", "SKIP LOGOS", "SKIP CUTSCENES", "DOCKED", "ALL TECH UPGRADES"}; // RL-NX: // RL-NX: // RL-NX: NATIVE GX debug label  // RL-NX (Stage 16c): FM RO ALIAS

    const bool debug = s_debug.load(std::memory_order_relaxed);
    const int tab = s_tab.load(std::memory_order_relaxed);
    const int n = tabCount(tab);
    const int* rows = tabRows(tab);
    const int sel = s_sel.load(std::memory_order_relaxed);

    int sw = 0, sh = 0;
    swdk::surface_size(&sw, &sh);
    if (sw <= 0 || sh <= 0) return false;
    // RL-NX (2026-11-27): large text: scale 6 at 720p (24x36 px cells' worth of letters), 8 at 1080p. The Game tab fits whole; the Debug tab's
    // 16 rows do not, so it shows as many rows as fit and scrolls with the selection (its range is printed on the tab line).
    int scale = sh / 120;
    if (scale < 3) scale = 3;
    if (scale > 8) scale = 8;
    const int fs = scale - 1;                   // the footer's scale
    const int cw = 4 * scale, lineH = 6 * scale + 4;
    const int rule = 2 * scale;                 // a divider line's gap
    const int border = 2 * scale, frame = scale;  // the gold border, then the thin inner frame
    const int pad = 5 * scale;
    const int inset = border + 2 + frame + 2 + pad;  // panel edge to content
    const int contentW = 30 * cw;
    const int footH = 6 * fs + 7;
    const int nFoot = 3;                        // the button lines, then the version line (RL-NX Stage176: the tabs are always shown)
    const int fixedH = 2 * inset + 2 * lineH + 2 * rule + nFoot * footH;
    int vis = (sh * 94 / 100 - fixedH) / lineH;
    if (vis > n) vis = n;
    if (vis < 3) vis = 3;
    static int off = 0;                         // render worker only: first row shown
    if (sel < off) off = sel;
    if (sel >= off + vis) off = sel - vis + 1;
    if (off + vis > n) off = n - vis;
    if (off < 0) off = 0;
    const int W = contentW + 2 * inset;
    const int H = fixedH + vis * lineH;
    const int x0 = (sw - W) / 2, y0 = (sh - H) / 2;
    const auto box = [&](int d, const float* c) { swdk::draw_rect(x0 + d, y0 + d, W - 2 * d, H - 2 * d, c); };
    box(0, kGold);
    box(border, kBg);
    box(border + 2, kLine);
    box(border + 2 + frame, kBg);

    const int cx = x0 + inset;
    int y = y0 + inset;
    const auto centred = [&](const char* t, int sc, int yy, const float* fg, const float* bg) {
        const int w = (int(strlen(t)) * 4 + 1) * sc;
        const char* lines[1] = {t};
        swdk::draw_text(x0 + (W - w) / 2, yy, sc, lines, 1, fg, bg);
    };
    centred(debug ? "ROGUELEADER-NX DEBUG OPTIONS" : "ROGUELEADER-NX OPTIONS", scale, y, kGold, kBg);
    y += lineH;
    {  // RL-NX (Stage176): GAME, EXTRAS and (R2_DEBUG_MENU=1) DEBUG. From the left edge when the row range needs the room.
        static const char* const kTabNames[] = {" GAME ", " DEBUG ", " EXTRAS "};  // by enum Tab
        const int shown = debug ? 3 : 2, gap = 3 * scale;
        int total = gap * (shown - 1);
        for (int i = 0; i < shown; i++) total += (int(strlen(kTabNames[kTabOrder[i]])) * 4 + 1) * scale;
        int tx = debug ? cx : x0 + (W - total) / 2;
        for (int i = 0; i < shown; i++) {
            const int id = kTabOrder[i];
            const char* t[1] = {kTabNames[id]};
            swdk::draw_text(tx, y, scale, t, 1, tab == id ? kGold : kDim, tab == id ? kBgRow : kBg);
            tx += (int(strlen(t[0])) * 4 + 1) * scale + gap;
        }
        if (vis < n) {  // scrolled: which rows are on show
            char rng[24];
            const int rs = fs - 1;
            snprintf(rng, sizeof rng, "%d-%d/%d", off + 1, off + vis, n);
            const char* rl[1] = {rng};
            swdk::draw_text(x0 + W - inset - (int(strlen(rng)) * 4 + 1) * rs, y + (lineH - 6 * rs) / 2, rs, rl, 1, kDim, kBg);
        }
        y += lineH;
    }
    swdk::draw_rect(cx, y, contentW, scale, kLine);
    y += rule;
    for (int k = 0; k < vis; k++) {
        const int i = off + k;
        const bool here = i == sel;
        const int r = rows[i];
        const int rowY = y + k * lineH;
        if (here) swdk::draw_rect(cx - pad / 2, rowY - 2, contentW + pad, lineH, kBgRow);
        char buf[40];
        snprintf(buf, sizeof buf, "%c %s", here ? '>' : ' ', r == kInputRecord ? "INPUT RECORD" : r == kInputReplay ? "INPUT REPLAY" : r == kUpdate ? "UPDATE" : r == kResolution ? "RESOLUTION" : r == kMissionTime ? "MISSION TIME" : r == kStickSensitivity ? "STICK SENSITIVITY" : r == kStickDeadzone ? "STICK DEADZONE" : r == kStickCurve ? "STICK RESPONSE" : kNames[r]);
        const char* lines[1] = {buf};
        swdk::draw_text(cx, rowY, scale, lines, 1, here ? kGold : kText, here ? kBgRow : kBg);
        if (r == kInputRecord || r == kInputReplay) { // RL-NX: atomic status for the render worker.
            const char* val[1] = {rt::input::tapeStatus(r == kInputReplay)};
            swdk::draw_text(cx + 21 * cw, rowY, scale, val, 1, kGreen, here ? kBgRow : kBg);
            continue;
        }
        if (r == kResolution) {  // RL-NX (Stage170)
            const char* val[1] = {rlnx::resolution::kOptions[resolutionIndex()].label};
            swdk::draw_text(cx + 16 * cw, rowY, scale, val, 1, kGreen, here ? kBgRow : kBg);
            continue;
        }
        if (r == kMissionTime) {  // RL-NX (Stage194)
            const char* val[1] = {kMissionTimes[missionTimeIndex()].label};
            swdk::draw_text(cx + 16 * cw, rowY, scale, val, 1, kGreen, here ? kBgRow : kBg);
            continue;
        }
        if (isStickRow(r)) {  // RL-NX (Stage176)
            char num[12];
            const int v = s_stick[r - kStickSensitivity].load(std::memory_order_relaxed);
            snprintf(num, sizeof num, "%d%%", v);
            const char* val[1] = {r == kStickCurve ? rlnx::stick::kCurveLabels[v] : num};
            swdk::draw_text(cx + 21 * cw, rowY, scale, val, 1, kGreen, here ? kBgRow : kBg);
            continue;
        }
        if (r == kUpdate) {  // RL-NX: the updater's state as short text (A does the next step)
            int pct = 0;
            char tag[32] = {}, msg[64] = {}, txt[20] = {};
            const int st = rlUpdaterState(&pct, tag, sizeof tag);
            rlUpdaterMessage(msg, sizeof msg);
            switch (st) {  // updater_switch.cpp State: 0 idle 1 checking 2 up to date 3 available 4 downloading 5 ready 6 failed
            case 0: snprintf(txt, sizeof txt, "A: CHECK"); break;
            case 1: snprintf(txt, sizeof txt, "CHECKING..."); break;
            case 2: snprintf(txt, sizeof txt, "UP TO DATE"); break;
            case 3: snprintf(txt, sizeof txt, "A: GET %s", tag); break;
            case 4: snprintf(txt, sizeof txt, "GETTING %d%%", pct); break;
            case 5: snprintf(txt, sizeof txt, "A: RESTART"); break;
            default: snprintf(txt, sizeof txt, "%s", msg); break;
            }
            for (char* p = txt; *p; ++p) *p = char(toupper(static_cast<unsigned char>(*p)));
            if (strlen(txt) > 15) txt[15] = '\0';
            const char* val[1] = {txt};
            swdk::draw_text(cx + 9 * cw, rowY, scale, val, 1, st == 6 ? kDim : kGreen, here ? kBgRow : kBg);
            continue;
        }
        const bool on = s_on[r].load(std::memory_order_relaxed);
        const char* val[1] = {r == kDocked ? (on ? "1080P" : "720P") : on ? "ON" : "OFF"};  // RL-NX (Stage192)
        swdk::draw_text(cx + 21 * cw, rowY, scale, val, 1, on || r == kDocked ? kGreen : kDim, here ? kBgRow : kBg);
    }
    y += vis * lineH;
    swdk::draw_rect(cx, y, contentW, scale, kLine);
    y += rule;
    // RL-NX (Stage176): the first line says what the selected extra does, 35 characters at most
    const char* help = "UP/DOWN MOVE   A SWITCH   - CLOSE";
    const int now = rows[sel % n];
    switch (now) {
    case kInvincible: help = "YOUR SHIP CANNOT BE DESTROYED"; break;
    case kInfiniteLives: help = "LOST SHIPS DO NOT COUNT"; break;
    case kInfiniteBombs: help = "BOMBS, TORPEDOES, MISSILES REFILL"; break;
    case kDocked: help = "TV ONLY, HANDHELD IS ALWAYS 720P"; break;  // RL-NX (Stage192)
    case kTechUpgrades: help = "ALL SHIPS, FROM THE NEXT MISSION"; break;  // RL-NX (Stage193)
    case kMissionTime: help = "TATOOINE, ACADEMY: NEXT START"; break;  // RL-NX (Stage194)
    case kSkipLogos: help = "FAST START, FROM THE NEXT LAUNCH"; break;
    case kSkipCutscenes: help = "PRESS B IN A CUTSCENE TO SKIP IT"; break;
    case kStickSensitivity: help = "HIGHER: FULL TURN COMES SOONER"; break;
    case kStickDeadzone: help = "RAISE IT IF YOUR SHIP DRIFTS"; break;
    case kStickCurve: help = "SMOOTH IS GENTLE NEAR THE CENTRE"; break;
    default: break;
    }
    centred(help, fs, y, kText, kBg);
    centred(isStickRow(now) ? "LEFT/RIGHT: CHANGE   L/R: TABS" : "L/R OR LEFT/RIGHT: TABS", fs, y + footH, kText, kBg);
    {  // RL-NX (2026-11-27): version and build, e.g. V0.1.0 4561 (main_switch.cpp; the build number counts build.sh runs)
        char ver[48];
        snprintf(ver, sizeof ver, "%s", rl_nx_version_label);
        for (char* q = ver; *q; ++q) *q = char(toupper(static_cast<unsigned char>(*q)));
        centred(ver, fs, y + nFoot * footH - footH, kDim, kBg);
    }
    return true;
}
