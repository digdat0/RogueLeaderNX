// RL-NX (2026-11-27): the restart the in-game updater ends with, done as SFA-NX's Restart does it
// (port/src/vi_shim.c shutdown_and_exit): every thread of this NRO must have ended, the GPU's memory and the services given
// back, and then libnx's own _exit returns to hbloader, which starts the NRO set by envSetNextLoad (the new version).
// Anything left running would execute the unloaded image, so if any thread cannot be ended the process is ended as a normal
// quit does and the update takes effect the next time the player starts RL-NX.
//
// Called on the game thread at a frame boundary (gx_bridge.cpp ensureFrame, after bridgeShutdown ended the GX worker).
#include <switch.h>

#include <cstdlib>

extern "C" {
void pc_log_line(const char* fmt, ...);
void melee_nx_log_flush(void);               // log_switch.cpp: wait until the log is on the card
int rlRelaunchPending(void);                  // updater_switch.cpp: the NRO to start next was set
void rlUpdaterReleaseNet(void);               // updater_switch.cpp: curl + sockets
void aurora_shutdown(void);                   // Aurora: ends its threads, SDL and the renderer's frame objects
void aurora_switch_dk_release_all(void);      // switch/deko/device.cpp: frees all GPU memory, queue and device
int kartpad_end_threads(void);                // clang_tls_switch.c: waits for the threads made through pthread, returns how many remain
__attribute__((noreturn)) void kartpad_exit_to_loader(void);
int rlProfThreadsStarted(void);               // prof_switch.cpp: libnx threads nothing can end
void rlHeapCheck(const char* where);          // RL-NX (Stage196): heap_check_switch.c
void rl_heap_begin_exit(void);                // RL-NX (Stage196): malloc_switch.c
void rlPmShutdown(void);                      // RL-NX (Stage 13): perfmon_switch.cpp - the PERF LOG reporter thread
}
void rlnxNativeJobsShutdown(); // RL-NX: no worker may retain caller-owned arrays.
void rlnxTexJobsShutdown();  // RL-NX: join after the Aurora FIFO drains.
namespace rt {
void hotNativeTotals(const char*); // RL-NX: Stage 41.
void eventsShutdown();                        // events.cpp: the timer thread
namespace input { void inputShutdown(); }     // input.cpp: the joystick thread
namespace audio { void shutdown(); }          // audio_switch.cpp: the audio-out thread and audout
void discReaderShutdown();                    // RL-NX (Stage196): hw/hw.cpp - the disc reading thread
void musyxDspShutdown();                      // RL-NX (Stage 13): hw/musyx_dsp.cpp - the DSP THREAD worker
}  // namespace rt

// RL-NX: flushed step marker, so a freeze in the teardown names its step in the log
// RL-NX (Stage196): and checks the heap first, so the log names the step that damages it
#define STEP(m) do { rlHeapCheck("before " m); pc_log_line("[rl-nx] leaving: " m); melee_nx_log_flush(); } while (0)
extern "C" __attribute__((noreturn)) void rlnxRelaunchTeardown(void) {
    const bool relaunch = rlRelaunchPending() != 0;
    pc_log_line("[rl-nx] leaving: %s", relaunch ? "relaunching through hbloader" : "ending the process");
    // RL-NX (Stage196): 1.0.3 crashed in here (LOGS 12302026-204546): freeing the texture list walked a free block that something
    // had written into. The whole heap goes away with this program, so from here on nothing is given back to it or taken from it.
    rl_heap_begin_exit();
    rt::hotNativeTotals("exit"); // RL-NX: Stage 41.
    STEP("input"); rt::input::inputShutdown();   // before SDL goes: it calls SDL_UpdateJoysticks
    STEP("events"); rt::eventsShutdown();
    STEP("disc reader"); rt::discReaderShutdown(); // RL-NX (Stage196)
    STEP("dsp"); rt::musyxDspShutdown();          // RL-NX (Stage 13): after events, so no new list is handed over
    STEP("perf log"); rlPmShutdown();             // RL-NX (Stage 13): the reporter thread
    STEP("audio"); rt::audio::shutdown();
    STEP("aurora"); aurora_shutdown();
    STEP("aurora ended");
    STEP("native jobs"); rlnxNativeJobsShutdown(); // RL-NX: guest caller has quiesced.
    STEP("texture jobs"); rlnxTexJobsShutdown();  // RL-NX:
    if (relaunch && rlProfThreadsStarted() == 0) {
        if (kartpad_end_threads() == 0) {
            STEP("gpu release"); aurora_switch_dk_release_all();  // memory still locked to the GPU would stop hbloader mapping the next NRO
            STEP("net release"); rlUpdaterReleaseNet();           // the updater's bsd session and transfer memory
            STEP("exit to loader"); kartpad_exit_to_loader();        // flushes, gives the fast-mem window back, libnx _exit -> hbloader
        }
        pc_log_line("[rl-nx] leaving: threads still running, plain exit (start RL-NX again to use the update)");
    } else if (relaunch) {
        pc_log_line("[rl-nx] leaving: the profiler's threads ran, plain exit (start RL-NX again to use the update)");
    }
    exit(0);  // wrapped: flushes the log, svcExitProcess
    __builtin_unreachable();
}
