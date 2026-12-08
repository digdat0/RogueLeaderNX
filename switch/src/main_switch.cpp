// RL-NX: the NRO's entry point.
//
// The boot sequence is the one in src/runtime/main.cpp - the desktop app this port parks - with the
// desktop parts left out: no launcher, no window, no settings file. What the game needs is the disc,
// the guest memory the apploader would have set up, and the guest's first fiber.
#include <cstdio>
#include <cstdlib>  // RL-NX: getenv/atoi for R2_PROFILE
#include <cstring>
#include <string>

#include <fcntl.h>
#include <switch.h>
#include <sys/stat.h>
#include <unistd.h>  // RL-NX: write/dup for the boot report (banner goes to the screen, not to stdout)

#include "hw/musyx_dsp.h"  // rt::audio::init (the MusyX/DSP interface this file provides)
#include "log_switch.h"  // melee_nx_log_capture_stdio: stdout/stderr -> logs/log.txt on the SD card
#include "log_sessions.h" // RL-NX: sequential archives keep prior perf/crash sessions.
#include "rl_boot.h"      // rt::findDiscSwitch, rt::bootDiscSwitch
#include "runtime.h"
#include "savestate.h"
#include "table.h"

// RL-NX: switch/src/perf_switch.cpp (thread placement policy from config/perf.cfg) and prof_switch.cpp
// (the 1 kHz sampling profiler). Declared here: rl_entry is built with Clang, apart from those files.
extern "C" void melee_nx_perf_init(void);
extern "C" void rlProfStartFor(int seconds);
namespace rt::gfx {
void menuLoadPrefs();       // RL-NX: menu_switch.cpp - config/settings.cfg, the - menu's saved rows
void menuApplyBootPrefs();  // RL-NX: the saved rows that are switched by a call (profiler, perf log, GPU timing)
}

#define RL_SD_ROOT "sdmc:/switch/RogueLeader-NX"
#define RL_LOG_PATH RL_SD_ROOT "/logs/log.txt"

// The build stamp: build.sh touches this file so the log's first line carries this build's time (an
// old .nro on the SD card is the most common "it still crashes").
const char rl_build_stamp[] = __DATE__ " " __TIME__;
// RL-NX (2026-11-27): "v0.1.0 4561" for the bottom of the - menu: the project version (CMake) and build.sh's run counter.
#if __has_include("build_number.h")
#include "build_number.h"
#endif
#ifndef RL_NX_BUILD_NUMBER
#define RL_NX_BUILD_NUMBER 0
#endif
#define RL_STR2(x) #x
#define RL_STR(x) RL_STR2(x)
extern "C" const char rl_nx_version_label[];
extern "C" const char rl_nx_version_label[] = "v" RL_NX_VERSION " " RL_STR(RL_NX_BUILD_NUMBER);
// RL-NX: the same stamp under the C name prof_switch.cpp reads for the profile header (a namespace-
// scope const has internal linkage in C++, so it is exported explicitly).
extern "C" const char rl_nx_build_stamp[];
extern "C" const char rl_nx_build_stamp[] = __DATE__ " " __TIME__;

namespace {

// RL-NX: the console's own stdout, kept before the log takes fd 1. melee_nx_log_capture_stdio
// dup2's the log over STDOUT_FILENO and STDERR_FILENO, so from then on printf reaches only
// logs/log.txt - on a console that was a black screen with no boot report at all. Writes through
// this saved descriptor still reach the console device, and consoleUpdate draws them.
int s_screenFd = -1;

// RL-NX: options. Red Two's switches are environment variables (R2_INPUT, R2_NO_XFB, R2_GX_DUMP,
// R2_UBER, ...) and a console has no shell to set them from, so the same names are read from
// settings.cfg in the port's folder: one KEY=VALUE per line, # starts a comment. Loaded before anything
// reads them, and every line that is set is logged, so a log always says how a build was run.
// RL-NX (v0.2.0): Embedded verified optimal settings, extracted to config/settings.cfg
// on first boot if the file does not yet exist. Deleting config/settings.cfg restores these.
static constexpr const char kDefaultSettingsCfg[] =
    "# RogueLeader-NX v0.2.0 optimized default settings\n"
    "R2_DEBUG_MENU=0\n"
    "R2_FPS=0\n"
    "R2_STATS=0\n"
    "R2_PROFILER=0\n"
    "R2_PERFLOG=0\n"
    "R2_GPU_TIMING=0\n"
    "R2_BRIDGE_THREAD=1\n"
    "R2_GP_THREAD=1\n"
    "R2_AUDIO_THREAD=1\n"
    "R2_FAST_PIPE=1\n"
    "R2_GP_RAW=1\n"
    "R2_FRAME_OVERLAP=1\n"
    "R2_NATIVE_MTX=1\n"
    "R2_VM_CENSUS=0\n"
    "R2_NATIVE_MOVIE=1\n"
    "R2_CP_LAG=1\n"
    "R2_HD_TEXTURES=0\n"
    "R2_ASYNC_VBLANK=1\n"
    "R2_DSP_FAST=1\n"
    "R2_DSP_THREAD=1\n"
    "R2_INVERT_FLIGHT=0\n"
    "R2_RUMBLE=1\n"
    "R2_GAME_LOG=0\n"
    "R2_FM_RO_ALIAS=0\n"
    "R2_FM_DIRTY_FILL=0\n"
    "R2_VM_CHECK=1\n"
#ifdef RL_NX_FASTMEM_PROBE
    "R2_FM_PROBE=1\n"
#else
    "R2_FM_PROBE=0\n"
#endif
    "R2_STALL_TRACE=0\n"
    "R2_BRIDGE_TIMING=0\n"
    "R2_FM_VM_ALIAS=0\n"
    "R2_VTX_LAYOUT_CACHE=1\n"
    "R2_TEX_JOBS=1\n"
    "R2_NATIVE_GX=1\n"
    "R2_REGCALL=1\n"
    "R2_NATIVE_CACHE=1\n"
    "R2_VM_FRAME=1\n"
    "R2_NATIVE_REVERB=1\n"
    "R2_NATIVE_JOBS=1\n"
    "R2_NATIVE_FIFO=1\n"
    "R2_NATIVE_VECTORS=1\n"
    "R2_QPS_LOOP=1\n"
    "R2_UNIFORM_DIRECT=1\n"
    "R2_INDEX_PATTERNS=1\n"
    "R2_TERRAIN_TIMING=0\n"
    "R2_NATIVE_TERRAIN=1\n"
    "R2_INPUT_OWNER=1\n"
    "R2_LIGHT_CACHE=1\n"
    "R2_QPS_37DC=1\n"
    "R2_QPS_33C4=1\n"
    "R2_SLOW_LEAF=1\n"
    "R2_HOT_NATIVES=1\n"
    "R2_HOT_LIGHTS=1\n"
    "R2_HOT_COLLISION=1\n"
    "R2_HOT_CULLING=1\n"
    "R2_HOT_OBJECTS=1\n"
    "R2_HOT_DRAWING=1\n"
    "R2_HOT_RANKS=1\n"
    "R2_HOT_TERRAIN=1\n"
    "R2_HOT_LARGE=1\n"
    "R2_BRIDGE_BP_FAST=0\n"
    "R2_FIFO_LIGHT_BLOCK=1\n"
    "R2_GX_DECODED=1\n"
    "R2_GX_PREPARED=0\n"
    "R2_GX_TRANSLATOR=1\n"
    "R2_GX_SCHEDULED=1\n"
    "R2_GX_MESHES=1\n"
    "R2_NATIVE_SCENE=0\n";

void loadOptions() {
    // RL-NX (2026-11-27): config/settings.cfg is the one options file (boot.cfg and menu.cfg are gone). The - menu rows
    // are written into it by the game; any other R2_* line (R2_DEBUG_MENU=1, diagnostics) is kept as written.
    // RL-NX (v0.2.0): If config/settings.cfg does not exist yet, extract the embedded optimized defaults.
    FILE* f = fopen(RL_SD_ROOT "/config/settings.cfg", "r");
    if (!f) {
        if (FILE* wf = fopen(RL_SD_ROOT "/config/settings.cfg", "wb")) {
            fwrite(kDefaultSettingsCfg, 1, sizeof(kDefaultSettingsCfg) - 1, wf);
            fclose(wf);
            rt::logf("opts", "extracted default optimized config/settings.cfg (v0.2.0)");
        }
        f = fopen(RL_SD_ROOT "/config/settings.cfg", "r");
        if (!f) return;
    }
    char line[1024]; // RL-NX: Stage 48 full campaign address-disable list.
    while (fgets(line, sizeof line, f)) {
        char* p = line;
        while (*p == ' ' || *p == '\t') p++;
        if (!*p || *p == '#' || *p == '\n' || *p == '\r') continue;
        char* eq = strchr(p, '=');
        if (!eq) continue;
        *eq = '\0';
        char* key = p;
        char* val = eq + 1;
        for (char* e = key + strlen(key); e > key && (e[-1] == ' ' || e[-1] == '\t');) *--e = '\0';
        for (char* e = val + strlen(val); e > val && (e[-1] == '\n' || e[-1] == '\r' || e[-1] == ' ');) *--e = '\0';
        if (!*key) continue;
        setenv(key, val, 1);
        rt::logf("opts", "%s=%s", key, val);
    }
    fclose(f);
}

// The boot report: the lines the screen shows, mirrored into the log through printf once stdout is
// the port's buffered writer (which is where every rt::logf line goes too).
void banner(const char* fmt, ...) {
    char buf[512];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    printf("%s\n", buf);
    // RL-NX: and onto the screen: through the descriptor saved before the log took stdout, then
    // one update, because libnx's console draws nothing until consoleUpdate is called.
    if (s_screenFd >= 0) {
        const size_t len = strlen(buf);
        write(s_screenFd, buf, len);
        write(s_screenFd, "\n", 1);
        consoleUpdate(NULL);
    }
}

}  // namespace

extern "C" void aurora_switch_dk_boot_screen(const char* title, float fraction, const char* detail, const char* hint);  // RL-NX: deko/device.cpp
extern "C" void aurora_shutdown(void);  // RL-NX: the no-disc exit (same calls as relaunch_switch.cpp)
extern "C" void aurora_switch_dk_release_all(void);
extern "C" int kartpad_end_threads(void);
extern "C" __attribute__((noreturn)) void kartpad_exit_to_loader(void);
extern "C" void rlUpdaterSetNroPath(const char* path);  // RL-NX (2026-11-27): updater_switch.cpp
extern "C" void rlUpdaterApplyPending(void);

int main(int argc, char** argv) {
    // RL-NX (2026-11-27): no text console any more. It showed a boot report for a moment before the renderer took the
    // screen (a flash on every start) and was where "no disc image" was said. The first thing on screen is now the
    // ROGUELEADERNX LOADING page, and the missing-disc message is drawn there (below). banner() writes the log only.
    s_screenFd = -1;

    // The SD card is on the console too (from here on everything printf'd is there, and this is
    // where the boot's own log lines go: a console screen cannot be attached to a bug report).
    mkdir(RL_SD_ROOT, 0777);
    mkdir(RL_SD_ROOT "/logs", 0777);
    mkdir(RL_SD_ROOT "/config", 0777);        // RL-NX: settings.cfg, Aurora's input.json
    mkdir(RL_SD_ROOT "/cache", 0777);         // RL-NX: deko/ shaders, aurora/ caches, update.nro
    mkdir(RL_SD_ROOT "/cache/aurora", 0777);  // Aurora's pipeline cache (dawn_cache.db) and bindings
    // RL-NX (2026-11-27): the in-game updater: where this NRO lives (argv[0]), and the leftovers of the last update
    rlUpdaterSetNroPath(argc > 0 ? argv[0] : nullptr);
    rlUpdaterApplyPending();
    char archivedLog[512]{}; // RL-NX: Preserve log.txt as log-NNNNNN.txt before starting this session.
    const int logFd = rlnx::open_session_log(RL_LOG_PATH, archivedLog, sizeof(archivedLog));
    if (logFd >= 0 && melee_nx_log_capture_stdio(logFd)) {
        printf("RogueLeader-NX %s, build %s\n", rl_nx_version_label, rl_build_stamp);  // RL-NX: the log's first line
        if (archivedLog[0]) printf("[session] previous log preserved at %s\n", archivedLog); // RL-NX:
    }
    else
        printf("warning: no log file at %s\n", RL_LOG_PATH);

    // Title takeover: applet mode has too little memory for the 256 MiB guest arena.
    const AppletType applet = appletGetAppletType();
    if (applet != AppletType_Application && applet != AppletType_SystemApplication)
        banner("WARNING: applet mode. Use title takeover (hold R while starting a game).");
    else
        banner("launch mode: title takeover (ok)");

    loadOptions();  // before anything reads an R2_* switch
    rt::gfx::menuLoadPrefs();  // RL-NX: the - menu's saved rows from config/settings.cfg (same file loadOptions just read)
    // RL-NX: R2_ICOUNT=1 (guest instruction metering) and R2_STATE_HASH=<frame>[,...] (the
    // differential harness) are read here, before the guest boots. Both are inert otherwise.
    rt::meterInit();
    // RL-NX: R2_DETERMINISTIC=1 - the guest's clock becomes a virtual one that moves one frame period per
    // presented frame (runtime/events.cpp), which is what makes a state hash at frame N comparable between
    // two runs, and a performance A/B the same work each time.
    rt::detInit();
    // RL-NX: R2_ORACLE=<n> - the oracle test (runtime/oracle.cpp): n guest functions are run under the
    // interpreter and under the recompiled code from identical bytes, and must agree.
    rt::oracleInit();
    // RL-NX: thread placement. perf.cfg (optional) picks the policy; the default "tuned" puts the game
    // thread alone on core 1 and Aurora's threads on the others, applied as each thread names itself
    // (Aurora's thread::set_current, deko seam in integrate-deko.py). Before this, nothing placed
    // them: Aurora's placement code is Linux/Windows only, so the render worker started on the
    // process's default core, which is the game thread's (to be confirmed by the THREAD log lines).
    melee_nx_perf_init();
    // RL-NX: settings.cfg R2_PROFILE=<seconds> samples the game thread (and placed Aurora threads) at
    // 1 kHz from here, then writes logs/profile-NNN.txt (switch/tools/prof_report.py reads it).
    if (const char* prof = getenv("R2_PROFILE"); prof && *prof) rlProfStartFor(atoi(prof));
    rt::gfx::menuApplyBootPrefs();  // RL-NX: saved PROFILER / PERF LOG / GPU TIMING rows

    rt::eventsInit();
    if (!rt::memInit()) rt::fatal("could not reserve the guest address space");
    rt::tableInit();

    const std::string disc = rt::findDiscSwitch();
    if (disc.empty()) {
        // RL-NX (2026-11-27): said on the loading page (the renderer is brought up for it, which is all that is needed to
        // draw text), not on a text console. The boot font has upper case only. + leaves, as the console screen did.
        banner("no disc image: put your Rogue Leader .iso/.rvz in %s", RL_SD_ROOT);
        rt::gfx::switchInit();
        // RL-NX: no button reached this loop. Nothing had told hid which controller styles this app wants (the game's
        // SDL gamepad init, which does, runs later), so configure them here and read all pads, not just the default one.
        padConfigureInput(8, HidNpadStyleSet_NpadStandard | HidNpadStyleTag_NpadHandheld);
        PadState pad = {};
        padInitializeAny(&pad);
        while (appletMainLoop()) {
            padUpdate(&pad);
            if (padGetButtonsDown(&pad) & (HidNpadButton_Plus | HidNpadButton_A | HidNpadButton_B)) break;
            aurora_switch_dk_boot_screen("ROGUELEADER-NX", -1.0f, "NO DISC IMAGE FOUND",
                                         "PUT YOUR ROGUE LEADER .ISO OR .RVZ IN SDMC:/SWITCH/ROGUELEADER-NX   PRESS + TO EXIT");
        }
        // RL-NX: + did nothing with a plain exit(0) here (Aurora's threads are running). Leave as the updater's restart does:
        // stop Aurora, give the GPU back, end the threads, then libnx returns to hbloader (the homebrew menu).
        aurora_shutdown();
        aurora_switch_dk_release_all();
        if (kartpad_end_threads() == 0) kartpad_exit_to_loader();
        exit(0);
    }
    banner("disc: %s", disc.c_str());
    if (!rt::discOpen(disc)) rt::fatal("cannot open the disc image %s", disc.c_str());

    rt::Ctx* boot = nullptr;
    rt::threadsInit(boot);
    const u32 entry = rt::bootDiscSwitch();
    // RL-NX: the renderer needs the window, and the console's framebuffer holds its buffer slots.
    // deko3d's swapchain configures the same slots and refuses a window that already has them
    // (nwindowConfigureBuffer answers LibnxError_AlreadyInitialized, and the release library aborts
    // inside dkSwapchainCreate), so the swapchain was skipped on a console - the game ran and the
    // screen stayed black. The boot report has been shown; everything from here is in logs/log.txt.
    rt::gfx::switchInit();  // Aurora: GX runs, the swapchain takes the window it just got back (§E 4)
    rt::audio::init();      // audout output, before the DSP starts producing blocks
    rt::hwInit();
    boot->msr = 0x2032;  // FP, IR, DR, RI; interrupts off until the guest's OS enables them
    rt::logf("boot", "%u recompiled functions; jumping to %s", rt::g_funcCount, rt::describeAddr(entry).c_str());
    rt::threadsRun(entry);  // the boot fiber runs the game; this thread only takes save states now
}
