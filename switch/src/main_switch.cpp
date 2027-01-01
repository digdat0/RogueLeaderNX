// RL-NX: the NRO's entry point.
//
// The boot sequence is the one in src/runtime/main.cpp - the desktop app this port parks - with the
// desktop parts left out: no launcher, no window, no settings file. What the game needs is the disc,
// the guest memory the apploader would have set up, and the guest's first fiber.
#include <cstdio>
#include <cstdlib>  // RL-NX: getenv/atoi for R2_PROFILE
#include <cstring>
#include <string>
#include <vector>

#include <fcntl.h>
#include <switch.h>
#include <sys/stat.h>
#include <unistd.h>  // RL-NX: write/dup for the boot report (banner goes to the screen, not to stdout)
#include <zlib.h>    // RL-NX (Stage133): crc32 for initial_cache.bin verification
#include <zstd.h>    // RL-NX (Stage133): streaming zstd extraction of initial_cache.bin

#include "menu_font.h"  // RL-NX (Stage204)
#include "settings_repair.h" // RL-NX (Stage187): missing or zeroed speed rows in settings.cfg
#include "hd_auto.h"       // RL-NX (Stage179): HD TEXTURES on by itself when a pack is there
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
// RL-NX (Stage188): only the player's rows go into the file (settings_repair.h); the others are the built-in values, which a
// file can change only while R2_DEBUG_MENU=1.
#define RL_NX_DEFAULTS_VERSION "1.0.0"  // RL-NX (Stage176): the release these defaults belong to
static constexpr const char kDefaultSettingsCfg[] =
    "# RogueLeader-NX v" RL_NX_DEFAULTS_VERSION " optimized default settings\n"
    "R2_DEBUG_MENU=0\n"
    "R2_FPS=0\n"
    "R2_STATS=0\n"
    "R2_PROFILER=0\n"
    "R2_PERFLOG=0\n"  // RL-NX (Stage179): off for new installs (about 5 KB of log a second); a saved 1 is kept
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
    "R2_RESOLUTION=1280x720\n"  // RL-NX (Stage176): wide
    "R2_DOCKED_1080=0\n"  // RL-NX (Stage192): 720p on the TV too, until the player asks for 1080p
    "R2_ASYNC_VBLANK=1\n"
    "R2_DSP_FAST=1\n"
    "R2_DSP_THREAD=1\n"
    "R2_INVERT_FLIGHT=0\n"
    "R2_RUMBLE=1\n"
    "R2_GAME_LOG=0\n"
    "R2_FM_RO_ALIAS=1\n"
    "R2_FM_DIRTY_FILL=0\n"
    "R2_VM_CHECK=1\n"
#ifdef RL_NX_FASTMEM_PROBE
    "R2_FM_PROBE=1\n"
#else
    "R2_FM_PROBE=0\n"
#endif
    "R2_STALL_TRACE=0\n"
    "R2_BRIDGE_TIMING=0\n"
    "R2_FM_VM_ALIAS=1\n"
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
    "R2_NATIVE_SCENE=0\n"
    "R2_SETTINGS_REPAIR=1\n";  // RL-NX (Stage187): nothing to repair in a new file

void loadOptions() {
    // RL-NX (2026-11-27): config/settings.cfg is the one options file (boot.cfg and menu.cfg are gone). The - menu rows
    // are written into it by the game; any other R2_* line (R2_DEBUG_MENU=1, diagnostics) is kept as written.
    // RL-NX (v0.2.0): If config/settings.cfg does not exist yet, extract the embedded optimized defaults.
    // RL-NX (Stage187): an existing file gets its missing rows and, once, its speed switches back (settings_repair.h). If
    // the card cannot be written the same values still apply to this run.
    static constexpr const char* kPath = RL_SD_ROOT "/config/settings.cfg";
    static constexpr const char* kTmp = RL_SD_ROOT "/config/settings.cfg.tmp";
    std::string text;
    bool existed = false;
    if (FILE* f = fopen(kPath, "rb")) {
        existed = true;
        char part[1024];
        size_t n;
        while ((n = fread(part, 1, sizeof part, f)) > 0) text.append(part, n);
        const bool bad = ferror(f) != 0;
        fclose(f);
        if (bad) {
            rt::logf("opts", "config/settings.cfg could not be read: defaults for this run, file left alone");
            text.clear();
        }
        const rlnx::settings_repair::Result fixed = rlnx::settings_repair::repair(text, kDefaultSettingsCfg);
        text = fixed.run;
        if (fixed.changed && !bad) {
            bool ok = false;
            if (FILE* wf = fopen(kTmp, "wb")) {
                ok = fwrite(fixed.text.data(), 1, fixed.text.size(), wf) == fixed.text.size();
                ok = fclose(wf) == 0 && ok;
            }
            if (ok) {
                remove(kPath);  // Horizon's rename does not replace an existing file
                ok = rename(kTmp, kPath) == 0;
            }
            rt::logf("opts", "settings repair: %d missing rows added, %d speed switches turned back on, %d rows now built in taken out%s",
                     fixed.added, fixed.raised, fixed.removed,
                     ok ? "" : " (could not be saved)");
        }
    }
    if (!existed) {
        const rlnx::settings_repair::Result fresh = rlnx::settings_repair::repair("# RogueLeader-NX settings\n", kDefaultSettingsCfg);
        text = fresh.run;
        if (FILE* wf = fopen(kPath, "wb")) {
            fwrite(fresh.text.data(), 1, fresh.text.size(), wf);
            fclose(wf);
            rt::logf("opts", "extracted default optimized config/settings.cfg (v" RL_NX_DEFAULTS_VERSION ")");
        }
    }
    for (size_t at = 0; at < text.size();) {
        size_t end = text.find('\n', at);
        if (end == text.npos) end = text.size();
        std::string line = text.substr(at, end - at);
        at = end + 1;
        char* p = line.data();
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

extern "C" void rlBootProgress(float fraction, const char* detail);  // RL-NX (Stage174): deko/device.cpp

// RL-NX (Stage133): One-time boot auto-extractor for single-file zstd-compressed initial_cache.bin.
// Extracts initial_dksh_cache.bin and initial_pipeline_cache.db into cache/seed/ atomically on first launch
// (or whenever packId changes), verified via CRC-32. Existing loose root files still work as fallback.
namespace {
#pragma pack(push, 1)
struct RlCacheBundleHeader {
    char magic[8];
    uint32_t version;
    uint32_t flags;
    uint64_t packId;
    uint64_t dkshUncomp;
    uint64_t dkshComp;
    uint32_t dkshCrc;
    uint64_t pipeUncomp;
    uint64_t pipeComp;
    uint32_t pipeCrc;
};
#pragma pack(pop)
static_assert(sizeof(RlCacheBundleHeader) == 64, "RlCacheBundleHeader size");

bool fileExistsNonEmpty(const char* path) {
    struct stat st{};
    return stat(path, &st) == 0 && st.st_size > 0;
}

bool extractZstdPayload(FILE* in, uint64_t compSize, uint64_t expectedUncomp, uint32_t expectedCrc,
                        const char* dstPath, uint64_t doneBefore, uint64_t allBytes) {
    if (compSize == 0 || expectedUncomp == 0) return true;
    std::string tmpPath = std::string(dstPath) + ".tmp";
    FILE* out = fopen(tmpPath.c_str(), "wb");
    if (!out) return false;

    ZSTD_DStream* dstream = ZSTD_createDStream();
    if (!dstream) {
        fclose(out);
        remove(tmpPath.c_str());
        return false;
    }
    ZSTD_initDStream(dstream);

    constexpr size_t kBufSize = 131072;
    std::vector<uint8_t> inBuf(kBufSize);
    std::vector<uint8_t> outBuf(kBufSize);
    uint64_t rem = compSize;
    uint64_t written = 0;
    uLong crc = crc32(0L, Z_NULL, 0);
    bool ok = true;

    while (rem > 0 && ok) {
        size_t toRead = rem < kBufSize ? static_cast<size_t>(rem) : kBufSize;
        size_t got = fread(inBuf.data(), 1, toRead, in);
        if (got != toRead) {
            ok = false;
            break;
        }
        rem -= got;
        ZSTD_inBuffer zin{inBuf.data(), got, 0};
        while (zin.pos < zin.size) {
            ZSTD_outBuffer zout{outBuf.data(), outBuf.size(), 0};
            size_t ret = ZSTD_decompressStream(dstream, &zout, &zin);
            if (ZSTD_isError(ret)) {
                ok = false;
                break;
            }
            if (zout.pos > 0) {
                if (fwrite(outBuf.data(), 1, zout.pos, out) != zout.pos) {
                    ok = false;
                    break;
                }
                crc = crc32(crc, outBuf.data(), static_cast<uInt>(zout.pos));
                written += zout.pos;
                // RL-NX (Stage174): the first 60% of the bar, by bytes written
                rlBootProgress(0.60f * float(doneBefore + written) / float(allBytes), "FIRST START: UNPACKING SHADERS");
            }
        }
    }

    ZSTD_freeDStream(dstream);
    fclose(out);

    if (!ok || written != expectedUncomp || static_cast<uint32_t>(crc) != expectedCrc) {
        printf("[seed] extract failed for %s (ok=%d wrote=%llu/%llu crc=%08x/%08x)\n",
               dstPath, ok ? 1 : 0, (unsigned long long)written, (unsigned long long)expectedUncomp,
               static_cast<uint32_t>(crc), expectedCrc);
        remove(tmpPath.c_str());
        return false;
    }
    remove(dstPath);
    if (rename(tmpPath.c_str(), dstPath) != 0) {
        remove(tmpPath.c_str());
        return false;
    }
    return true;
}

void extractInitialCacheBundle() {
    const char* bundlePath = RL_SD_ROOT "/initial_cache.bin";
    FILE* f = fopen(bundlePath, "rb");
    if (!f) return;

    RlCacheBundleHeader hdr{};
    if (fread(&hdr, 1, sizeof(hdr), f) != sizeof(hdr) ||
        memcmp(hdr.magic, "RLCACHE1", 8) != 0 || hdr.version != 1 || hdr.flags != 1) {
        printf("[seed] %s: invalid header, ignoring\n", bundlePath);
        fclose(f);
        return;
    }

    mkdir(RL_SD_ROOT "/cache/seed", 0777);
    const char* stampPath = RL_SD_ROOT "/cache/.seed_id";
    const char* dkshOut = RL_SD_ROOT "/cache/seed/initial_dksh_cache.bin";
    const char* pipeOut = RL_SD_ROOT "/cache/seed/initial_pipeline_cache.db";

    char expectedStamp[32];
    snprintf(expectedStamp, sizeof(expectedStamp), "%016llx", (unsigned long long)hdr.packId);
    if (FILE* sf = fopen(stampPath, "rb")) {
        char haveStamp[32]{};
        size_t n = fread(haveStamp, 1, sizeof(haveStamp) - 1, sf);
        fclose(sf);
        while (n > 0 && (haveStamp[n - 1] == '\n' || haveStamp[n - 1] == '\r' || haveStamp[n - 1] == ' '))
            haveStamp[--n] = '\0';
        const bool dkshOk = (hdr.dkshUncomp == 0) || fileExistsNonEmpty(dkshOut);
        const bool pipeOk = (hdr.pipeUncomp == 0) || fileExistsNonEmpty(pipeOut);
        if (strcmp(haveStamp, expectedStamp) == 0 && dkshOk && pipeOk) {
            printf("[seed] initial_cache.bin (id=%s) already extracted\n", expectedStamp);
            fclose(f);
            return;
        }
    }

    printf("[seed] extracting initial_cache.bin (id=%s, dksh=%llu->%llu, pipe=%llu->%llu)...\n",
           expectedStamp, (unsigned long long)hdr.dkshComp, (unsigned long long)hdr.dkshUncomp,
           (unsigned long long)hdr.pipeComp, (unsigned long long)hdr.pipeUncomp);
    const uint64_t all = hdr.dkshUncomp + hdr.pipeUncomp;
    const bool ok1 = extractZstdPayload(f, hdr.dkshComp, hdr.dkshUncomp, hdr.dkshCrc, dkshOut, 0, all);
    const bool ok2 = ok1 && extractZstdPayload(f, hdr.pipeComp, hdr.pipeUncomp, hdr.pipeCrc, pipeOut, hdr.dkshUncomp, all);
    fclose(f);

    if (ok1 && ok2) {
        if (FILE* sf = fopen(stampPath, "wb")) {
            fprintf(sf, "%s\n", expectedStamp);
            fclose(sf);
        }
        printf("[seed] extraction complete -> %s/cache/seed/\n", RL_SD_ROOT);
    } else {
        printf("[seed] extraction failed; falling back to existing cache files\n");
    }
}
}  // namespace

// RL-NX (Stage174): called by switch/deko/device.cpp between the first loading picture and the shader load
extern "C" void rlBootUnpackShaders(void) { extractInitialCacheBundle(); }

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
    mkdir(RL_SD_ROOT "/mods", 0777);          // RL-NX (Stage176): made at every start, so an HD texture pack has a folder to
    mkdir(RL_SD_ROOT "/mods/hd", 0777);       // be copied into (gx_bridge.cpp kHdDir); an existing one is left as it is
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

    // RL-NX (Stage174): initial_cache.bin is unpacked by the renderer's set-up, once the loading screen is up (rlBootUnpackShaders).

    // Title takeover: applet mode has too little memory for the 256 MiB guest arena.
    const AppletType applet = appletGetAppletType();
    if (applet != AppletType_Application && applet != AppletType_SystemApplication)
        banner("WARNING: applet mode. Use title takeover (hold R while starting a game).");
    else
        banner("launch mode: title takeover (ok)");

    loadOptions();  // before anything reads an R2_* switch
    // RL-NX (Stage179): before the next line, which reads the file again
    if (rlnx::hd_auto::apply(RL_SD_ROOT "/mods/hd", RL_SD_ROOT "/config/settings.cfg"))
        rt::logf("opts", "texture pack found in mods/hd: HD TEXTURES switched on (once; the - menu decides from now on)");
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
    rt::clockInit();  // RL-NX (Stage193): time of day in missions (Imperial Academy Heist, Tatooine)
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
    rlnx::menu_font::loadFromDisc();  // RL-NX (Stage204): the game's own fonts for the loading screen and the - menu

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
