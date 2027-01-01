// RL-NX (Stage173): the PC test program's own layer: clock, log, silent audio and the boot sequence of
// switch/src/main_switch.cpp. Options come from a settings file and the command line, both KEY=VALUE.
//   rlnx_pc <disc image> <settings.cfg> [KEY=VALUE...]
#include <array>
#include <atomic>
#include "hotkeys.h"
#include <atomic>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <thread>
#include <windows.h>
#include <mmsystem.h>
#undef min
#undef max
#include "hw/musyx_dsp.h"
#include "log_switch.h"
#include "perfmon.h"
#include "rl_boot.h"
#include "runtime.h"
#include "savestate.h"
#include "settings.h"  // RL-NX (Stage193)
#include "table.h"
#include "native_jobs.h"
#include "tex_jobs.h"
#include <intrin.h>
#include <filesystem>
#include "stage136.h"
#include <switch.h>
#ifdef RL_NX_PCPROFILE
extern "C" int __llvm_profile_write_file(void); extern "C" void __llvm_profile_set_filename(const char*);
#endif

namespace rt { unsigned g_pcFrame = 0; bool g_pcSide = true; }  // game frames, for counters in shared sources
extern "C" {
static uint64_t rawTick(void) {  // from the cycle counter: thousands of reads per frame, and QueryPerformanceCounter costs far more
    static const struct Cal { uint64_t t0; double k; } c = [] {
        LARGE_INTEGER f, a, b; QueryPerformanceFrequency(&f); QueryPerformanceCounter(&a);
        const uint64_t t0 = __rdtsc();
        do QueryPerformanceCounter(&b); while (b.QuadPart - a.QuadPart < f.QuadPart / 10);
        const uint64_t t1 = __rdtsc();
        return Cal{t0, double(b.QuadPart - a.QuadPart) / double(f.QuadPart) * 19200000. / double(t1 - t0)};
    }();
    return uint64_t(double(__rdtsc() - c.t0) * c.k) + 19200000u;
}
// The game's clock can run faster than real time (R2_MENU_SPEED, menus only): tick = base + (raw - from) * rate
struct Clock { uint64_t from, base, rate; };
static std::atomic<const Clock*> s_clock{nullptr};
uint64_t rlPcTick(void) {
    const uint64_t raw = rawTick();
    const Clock* k = s_clock.load(std::memory_order_acquire);
    return k ? k->base + (raw - k->from) * k->rate : raw;
}
void rlPcSpeed(unsigned rate) {
    const Clock* k = s_clock.load();
    if ((k ? k->rate : 1) == rate) return;
    s_clock.store(new Clock{rawTick(), rlPcTick(), rate}, std::memory_order_release);
}
unsigned rlPcRate(void) { const Clock* k = s_clock.load(std::memory_order_acquire); return k ? unsigned(k->rate) : 1u; }
void rlPcSleepNs(int64_t ns) {  // the plain Windows sleep is a 15.6 ms grid
    if (ns <= 0) { std::this_thread::yield(); return; }
    if (const Clock* k = s_clock.load(std::memory_order_acquire)) ns /= int64_t(k->rate);
    static thread_local HANDLE t = CreateWaitableTimerExW(nullptr, nullptr, 2 /* high resolution */, TIMER_ALL_ACCESS);
    LARGE_INTEGER due; due.QuadPart = -(ns / 100 + 1);
    if (t && SetWaitableTimer(t, &due, 0, nullptr, nullptr, FALSE)) WaitForSingleObject(t, INFINITE);
    else std::this_thread::sleep_for(std::chrono::nanoseconds(ns));
}
// --- threads: names, console cores, CPU time -----------------------------------------------
struct PcThread { HANDLE h; uint32_t id; const char* name; int core; };
static PcThread s_threads[32];
static std::atomic<int> s_threadCount{0};
static thread_local int s_self = -1;
void rlPcThread(const char* name) {
    if (s_self >= 0) return;
    static const struct { const char *match, *name; int core; } kKnown[] = {  // cores as perf_switch.cpp places them
        {"Main", "game", 1}, {"FIFO", "fifo", 0}, {"render worker", "render", 2}, {"gx_bridge", "gx_bridge", 2}, {"dsp", "dsp_mix", 2}};
    const char* shown = nullptr; int core = 0;
    for (const auto& k : kKnown) if (strstr(name, k.match)) { shown = k.name; core = k.core; break; }
    const int i = s_threadCount.fetch_add(1);
    if (i >= 32) return;
    HANDLE h; DuplicateHandle(GetCurrentProcess(), GetCurrentThread(), GetCurrentProcess(), &h, 0, FALSE, DUPLICATE_SAME_ACCESS);
    char* copy = _strdup(name); for (char* p = copy; *p; ++p) if (*p == ' ') *p = '_';
    s_threads[i] = {h, GetCurrentThreadId(), shown ? shown : copy, core};
    s_self = i;
}
Handle rlPcThisThread(void) { if (s_self < 0) rlPcThread("other"); return Handle(s_self + 1); }
int rlPcThreadCore(Handle t) { return t && int(t) <= s_threadCount.load() ? s_threads[t - 1].core : 0; }
uint64_t rlPcThreadTicks(Handle t) {
    static const double perTick = [] {  // cycle counter against the 19.2 MHz clock
        ULONG64 a, b; const uint64_t t0 = rawTick(); a = __rdtsc();
        while (rawTick() - t0 < 192000) {} b = __rdtsc(); return double(b - a) / double(rawTick() - t0); }();
    ULONG64 c = 0;
    if (!t || int(t) > s_threadCount.load() || !s_threads[t - 1].h || !QueryThreadCycleTime(s_threads[t - 1].h, &c)) return 0;
    return uint64_t(double(c) / perTick);
}
int rlnx_perf_threads(Handle* handles, const char** names, int max) {
    int n = 0;
    for (int i = 0; i < s_threadCount.load() && i < 32 && n < max; ++i) if (s_threads[i].name) { handles[n] = Handle(i + 1); names[n++] = s_threads[i].name; }
    return n;
}
void melee_nx_perf_background_thread(const char* name) { rlPcThread(name); }
void rlnxBridgeThreadStarted(void) { rlPcThread("gx_bridge"); }
void rlnxDspThreadStarted(void) { rlPcThread("dsp_mix"); }
void rlnxDiscThreadStarted(void) { rlPcThread("dvd_read"); }  // RL-NX (Stage187)
// --- events ----------------------------------------------------------------------------------
void ueventCreate(UEvent* e, bool autoclear) { e->impl = CreateEventW(nullptr, !autoclear, FALSE, nullptr); }
void ueventSignal(UEvent* e) { if (e->impl) SetEvent(e->impl); }
Result rlPcWait(UEvent* e, uint64_t ns) { return !e->impl || WaitForSingleObject(e->impl, DWORD(ns / 1000000u + 1u)) != WAIT_OBJECT_0; }
// --- helper cores: none, the callers run the work themselves ---------------------------------
bool rlnxNativeJobsEnabled() { return false; }
bool rlnxNativeArray(RlArrayKernel, void*, uint32_t, uint32_t) { return false; }
bool rlnxNativeCore2(void (*)(void*), void*, void (*)(void*), void*) { return false; }
bool rlnxNativeCore2Async(void (*)(void*), void*) { return false; }
void rlnxNativeCore2WaitAsync() {}
}
bool rlnxTerrainLift(bool) { return false; } // RL-NX (Stage174)
extern "C" void rlBootProgress(float, const char*) {} // RL-NX (Stage174): the console's loading bar
bool rlnxTerrainThread(void (*loop)(void*)) { std::thread([loop] { rlPcThread("terrain_jobs"); loop(nullptr); }).detach(); return true; }
extern "C" {
bool rlnxTexJobsEnabled() { return false; }
bool rlnxTexJobPair(RlTexRows, void*, uint32_t) { return false; }
// --- fused multiply-add: this PC has no such instruction and the C library's is about 50 times slower than the console's.
// The guest's operands are singles, whose product a double holds exactly, so only double rounding of the sum can differ.
double fma(double a, double b, double c) { return a * b + c; }
float fmaf(float a, float b, float c) { return float(double(a) * double(b) + double(c)); }
// --- console pieces with no meaning here -----------------------------------------------------
void kartpad_deko_defer_submit_flush(bool) {}
void kartpad_deko_flush_if_deferred() {}
void rl136heap(int, uint64_t* v) { for (int i = 0; i < 4; ++i) v[i] = 0; }
void rlProfDumpNow(const char*) {}
int rlProfEnabled(void) { return 0; }
void rlProfSetEnabled(int) {}
void rlPmFrame(uint64_t gameNs, uint64_t presentNs);
// R2_SAMPLE=<thread name>: samples that thread's instruction pointer every ms once the mission runs at real speed;
// each sample is a line "side address" in R2_SAMPLE_FILE (symbols: profile_pc.py)
static void sampler(const char* name) {
    FILE* f = fopen((std::string(getenv("R2_SAMPLE_FILE")) + "." + name).c_str(), "w");
    FILE* g = strcmp(name, "game") ? nullptr : fopen((std::string(getenv("R2_SAMPLE_FILE")) + ".stack").c_str(), "w"); // guest call chain: calls_pc.py
    for (;;) {
        Sleep(1);
        const Clock* k = s_clock.load();
        if (!f || !k || k->rate != 1) continue;
        for (int i = 0; i < std::min(s_threadCount.load(), 32); ++i) {
            if (!s_threads[i].name || strcmp(s_threads[i].name, name)) continue;
            CONTEXT c{}; c.ContextFlags = CONTEXT_CONTROL;
            if (SuspendThread(s_threads[i].h) == DWORD(-1)) continue;
            const bool ok = GetThreadContext(s_threads[i].h, &c);
            uint64_t ret = 0; memcpy(&ret, reinterpret_cast<void*>(c.Rsp), 8);
            uint32_t chain[48]; int depth = 0; // the guest's back chain: [sp] = the caller's frame, whose +4 holds the return address
            if (g) {
                chain[depth++] = rt::curCtx().lr;
                for (uint32_t sp = rt::curCtx().r[1]; depth < 48 && sp - 0x80000000u < 0x01800000u && !(sp & 3);) {
                    const uint32_t up = rt::ld32be(rt::arenaPtr(sp));
                    if (up <= sp || up - 0x80000000u >= 0x01800000u) break;
                    chain[depth++] = rt::ld32be(rt::arenaPtr(up + 4));
                    sp = up;
                }
            }
            ResumeThread(s_threads[i].h);
            if (!ok) continue;
            if (g) { fprintf(g, "%d %llx", int(rt::g_pcSide), (unsigned long long)c.Rip); for (int d = 0; d < depth; ++d) fprintf(g, " %x", chain[d]); fputc('\n', g); }
            HMODULE m = nullptr; char lib[260] = "";
            if (c.Rip >> 32 != 1 && GetModuleHandleExA(6, reinterpret_cast<LPCSTR>(c.Rip), &m)) {
                GetModuleFileNameA(m, lib, sizeof lib);
                for (char* p = lib; *p; ++p) if (*p == ' ') *p = '_';
                const char* base = strrchr(lib, '\\');
                fprintf(f, "%d %llx %s+%llx %llx\n", int(rt::g_pcSide), (unsigned long long)c.Rip, base ? base + 1 : lib, (unsigned long long)(c.Rip - uint64_t(m)), (unsigned long long)ret);
            } else fprintf(f, "%d %llx\n", int(rt::g_pcSide), (unsigned long long)c.Rip);
        }
        static thread_local unsigned n = 0; if (++n % 500 == 0) { fflush(f); if (g) fflush(g); }
    }
}
// R2_COMPARE=1: g_pcSide flips every 32 game frames; the CPU time each thread used per frame is summed for each side
// (the 8 frames after a flip are left out). Shared code reads g_pcSide where it chooses between the old and new way.
static void compareSides() {
    static const char* const on = getenv("R2_COMPARE");
    if (!on || *on == '0') return;
    static uint64_t from[32], n[2]; static double sum[2][32], sq[2]; static uint64_t wall0; static double wall[2];
    const unsigned f = rt::g_pcFrame % 32u;
    const int threads = std::min(s_threadCount.load(), 32);
    ULONG64 c[32]{};
    if (f != 8 && f != 31) return;
    for (int i = 0; i < threads; ++i) if (s_threads[i].h) QueryThreadCycleTime(s_threads[i].h, &c[i]);
    if (f == 8) { memcpy(from, c, sizeof from); wall0 = rawTick(); return; }
    if (s_clock.load() && s_clock.load()->rate == 1 && from[0]) {  // measured in the mission only
        const int side = rt::g_pcSide;
        const double ms = 23. * 3.2e6;
        for (int i = 0; i < threads; ++i) sum[side][i] += double(c[i] - from[i]) / ms;
        wall[side] += double(rawTick() - wall0) / 19200. / 23.;
        ++n[side];
        if (n[0] && n[1] && (n[0] + n[1]) % 20 == 0) {
            printf("[compare] blocks %llu/%llu, ms per frame old -> new: frame %.2f -> %.2f", (unsigned long long)n[0], (unsigned long long)n[1], wall[0] / n[0], wall[1] / n[1]);
            for (int i = 0; i < threads; ++i)
                if (sum[0][i] / n[0] > .05) printf(", %s %.2f -> %.2f", s_threads[i].name, sum[0][i] / n[0], sum[1][i] / n[1]);
            printf("\n");
        }
    }
    rt::g_pcSide = !rt::g_pcSide;
}
void rlProfMark(int id) {  // as prof_switch.cpp: a frame closes at the next mark 0
    static uint64_t mark[4];
    const uint64_t t = armTicksToNs(rlPcTick());
    if (id == 0 && mark[0] && mark[1] > mark[0] && mark[2] >= mark[1] && mark[3] >= mark[2]) rlPmFrame(mark[1] - mark[0], t - mark[1]);
    mark[id & 3] = t;
    if (id == 0) { ++rt::g_pcFrame; compareSides(); }
}
void rlUpdaterActivate(void) {}
int rlUpdaterState(int* percent, char* tag, size_t n) { if (percent) *percent = 0; if (tag && n) *tag = 0; return 0; }
void rlUpdaterMessage(char* out, size_t n) { if (out && n) *out = 0; }
void rlnxClockInit(void) {}
void rlnxPresentBars(int) {}
void aurora_switch_set_docked_res(int) {}  // RL-NX (Stage191)
// RL-NX (Stage192): R2_DOCK_EVERY=<seconds> docks and undocks the PC program again and again, starting docked; 0 = handheld
int rlnxDocked(void) {
    static const int every = getenv("R2_DOCK_EVERY") ? atoi(getenv("R2_DOCK_EVERY")) : 0;
    static const uint64_t t0 = rlPcTick();
    return every > 0 && (rlPcTick() - t0) / 19200000u / unsigned(every) % 2 == 0;
}
int rlnxDockedPoll(void) { return rlnxDocked(); }
// RL-NX (Stage196): R2_RELAUNCH=<seconds>: ends the program with the console restart's own steps (relaunch_switch.cpp)
int rlnxRelaunchRequested(void) {
    static const int after = getenv("R2_RELAUNCH") ? atoi(getenv("R2_RELAUNCH")) : 0;
    static const uint64_t t0 = rlPcTick();
    return after > 0 && (rlPcTick() - t0) / 19200000u >= unsigned(after);
}
void aurora_shutdown(void); void rlPmShutdown(void);
}
namespace rt { void discReaderShutdown(); void eventsShutdown(); void musyxDspShutdown(); namespace input { void inputShutdown(); } }
extern "C" {
void rlnxRelaunchTeardown(void) {
    const auto step = [](const char* m) { printf("[rl-nx] leaving: %s\n", m); fflush(stdout); };
    step("input"); rt::input::inputShutdown();
    step("events"); rt::eventsShutdown();
    step("disc reader"); rt::discReaderShutdown();
    step("dsp"); rt::musyxDspShutdown();
    step("perf log"); rlPmShutdown();
    step("aurora"); aurora_shutdown();
    step("aurora ended"); _exit(0);
}
// SD card paths live in the build folder
static std::string sdPath(const char* p) {
    static const char kSd[] = "sdmc:/switch/RogueLeader-NX/";
    return strncmp(p, kSd, sizeof kSd - 1) ? p : std::string(RL_NX_PC_SD) + (p + sizeof kSd - 1);
}
FILE* fopen(const char* p, const char* m) { return _wfopen(std::filesystem::path(sdPath(p)).c_str(), std::filesystem::path(m).c_str()); }
int rl_log_extra_on = 0;
void rl_log_set_extra(int on) { rl_log_extra_on = on; }
void melee_nx_log_init(void) {}
double melee_nx_log_now_ms(void) { return double(rlPcTick()) / 19200.0; }
void melee_nx_log_write(const char* b, size_t n) { fwrite(b, 1, n, stdout); fflush(stdout); }
void melee_nx_log_write_critical(const char* b, size_t n) { fwrite(b, 1, n, stdout); fflush(stdout); }
void melee_nx_log_flush(void) { fflush(stdout); }
void melee_nx_log_shutdown(void) { fflush(stdout); }
void rl_nx_prof_anchor(void) {}
extern const char rl_nx_version_label[]; const char rl_nx_version_label[] = "pctest";
}

void pc_log_line_v(const char* fmt, va_list a) { vprintf(fmt, a); putchar(10); fflush(stdout); }
extern "C" void pc_log_line(const char* fmt, ...) { va_list a; va_start(a, fmt); pc_log_line_v(fmt, a); va_end(a); }
namespace rt::gfx { void menuLoadPrefs(); void menuApplyBootPrefs(); }
void rlnxNativeJobsSet(bool) {}
void rlnxTexJobsSet(bool) {}
RlNativeJobTotals rlnxNativeJobTotals() { return {}; }
RlTexJobTotals rlnxTexJobTotals() { return {}; }
void s136::applyRenderCore() {}
bool s136::fifoProducer() { return rlPcThreadCore(rlPcThisThread()) == 0; }
namespace swdk {
// RL-NX (Stage176): R2_MENU_SCRIPT=<button>,... presses the - menu's buttons one after the other and prints what it draws
static bool g_menuDump = false;
static std::vector<uint32_t> g_menuShown;  // RL-NX (Stage202): as the console's image: only the parts reported as changed get there
static int g_menuStep = 0;
static std::vector<std::array<int, 4>> g_menuNew;
void draw_rect(int, int, int, int, const float*) {}
void draw_text(int, int, int, const char* const*, int, const float*, const float*) {}
static std::vector<uint32_t> g_fpsShown;  // RL-NX (Stage203): must be told about every change, as the menu
static bool g_fpsNew = false;
static std::vector<uint32_t> g_bootShown;  // RL-NX (Stage204): the loading screen; from row g_bootRows on it is new
static int g_bootRows = -1, g_bootStep = 0;
void menu_picture_changed(int which, int x0, int y0, int x1, int y1) { if (which == 2) { g_bootRows = y0; return; } if (which == 1) { g_fpsNew = true; return; } g_menuNew.push_back({x0, y0, x1, y1}); }
void menu_picture_release(int which) { if (which == 2) { printf("[boot-draw] memory given back\n"); return; } if (which == 1) return; g_menuShown.clear(); g_menuNew.clear(); }
void menu_picture_draw(int which, const uint32_t* p, int w, int h, int left, int top) {
    if (which == 2) {
        if (g_bootShown.empty() && g_bootRows != 0) printf("[boot-draw] <<< not all of it sent the first time\n");
        g_bootShown.resize(size_t(w) * size_t(h));
        memcpy(&g_bootShown[size_t(g_bootRows) * w], p + size_t(g_bootRows) * w, size_t(h - g_bootRows) * size_t(w) * 4);
        printf("[boot-draw] %dx%d at %d,%d from row %d%s\n", w, h, left, top, g_bootRows, memcmp(g_bootShown.data(), p, g_bootShown.size() * 4) ? " <<< a change was not sent" : "");
        const char* to = getenv("R2_SHOT_DIR");
        FILE* f = to ? fopen((std::string(to) + "/boot" + std::to_string(g_bootStep++) + ".ppm").c_str(), "wb") : nullptr;
        if (!f) return;
        fprintf(f, "P6\n%d %d\n255\n", w, h);
        for (const uint32_t q : g_bootShown) { const unsigned char c[3] = {(unsigned char)q, (unsigned char)(q >> 8), (unsigned char)(q >> 16)}; fwrite(c, 1, 3, f); }
        fclose(f);
        return;
    }
    if (which == 1) {
        if (g_fpsNew) g_fpsShown.assign(p, p + size_t(w) * size_t(h)), g_fpsNew = false;
        if (g_fpsShown.size() != size_t(w) * size_t(h) || memcmp(g_fpsShown.data(), p, g_fpsShown.size() * 4) != 0) printf("[menu-draw] <<< the counter changed unreported\n");
        unsigned long long sum = 0;
        for (const uint32_t q : g_fpsShown) sum = sum * 31 + q;
        printf("[fps-draw] %dx%d at %d,%d sum %llx\n", w, h, left, top, sum);
        return;
    }
    if (g_menuShown.size() != size_t(w) * size_t(h)) g_menuShown.assign(size_t(w) * size_t(h), 0xFFFF00FF), g_menuNew.push_back({0, 0, w, h});
    for (const auto& r : g_menuNew) for (int y = r[1]; y < r[3]; y++) memcpy(&g_menuShown[size_t(y) * w + r[0]], p + size_t(y) * w + r[0], size_t(r[2] - r[0]) * 4);
    g_menuNew.clear();
    if (memcmp(g_menuShown.data(), p, g_menuShown.size() * 4) != 0) printf("[menu-draw] <<< a changed part was not reported\n");
    const char* dir = getenv("R2_SHOT_DIR");
    if (!g_menuDump || !dir) return;
    FILE* f = _wfopen(std::filesystem::path(std::string(dir) + "/menu" + std::to_string(g_menuStep) + ".ppm").c_str(), L"wb");
    if (!f) return;
    fprintf(f, "P6\n%d %d\n255\n", w, h);
    for (const uint32_t q : g_menuShown) { const unsigned char c[3] = {(unsigned char)q, (unsigned char)(q >> 8), (unsigned char)(q >> 16)}; fwrite(c, 1, 3, f); }
    fclose(f);
    (void)left; (void)top;
}
bool overlay_fps_enabled() { return false; }
void overlay_fps_set(bool) {}
void surface_size(int* w, int* h) { const bool tv = getenv("R2_MENU_1080") != nullptr; *w = tv ? 1920 : 1280; *h = tv ? 1080 : 720; }  // RL-NX (Stage202)
}
namespace rt {
const char* symName(u32) { return nullptr; }
namespace audio {
void init() {}
void push(const u8*, u32, u32) {}
void setThreaded(bool) {}
bool threaded() { return false; }
void deviceEvent(const void*) {}
std::string perfText() { return {}; }
}
// the desktop front end: referenced by the desktop entry in gx_bridge.cpp, never reached from switchInit
[[noreturn]] static void desktopOnly(const char* n) { fatal("%s: desktop only", n); }
namespace gfx {
void applyDisplaySettings() { desktopOnly(__func__); }
void drawShaderProgress(u32, u32, u64, u64, u64) { desktopOnly(__func__); }
std::string launcherDisc() { desktopOnly(__func__); }
bool launcherFrame() { desktopOnly(__func__); }
void launcherOpen() { desktopOnly(__func__); }
void launcherSetDisc(const std::string&, const std::string&) { desktopOnly(__func__); }
void menuImGuiInit(const void*) {}
}
namespace mods { bool portable() { return true; } void texturesInit() {} }
namespace ra { void idle() {} }
namespace settings { const char* hotkeyDefault(int, bool) { return ""; } std::string summary() { return {}; } }
}
#include "menu_font.h"
extern "C" bool rl_nx_menu_draw();
extern "C" void rl_nx_menu_print(void);
extern "C" void rl_nx_fps_draw(int fps);
extern "C" void rl_nx_boot_draw(float fraction, const char* detail, const char* hint);
extern "C" void rl_nx_boot_end();
namespace rt::hotkeys { extern std::array<std::atomic<bool>, PadCount> s_padEdge; }
static void menuScript(const char* e) {  // RL-NX (Stage176)
    static const char* const names[] = {"MINUS", "UP", "DOWN", "LEFT", "RIGHT", "A", "L", "R"};  // hotkeys::MenuPad
    Sleep(6000);
    std::string all = e;
    for (size_t i = 0; i < all.size();) {
        size_t j = all.find(',', i); if (j == all.npos) j = all.size();
        const std::string b = all.substr(i, j - i); i = j + 1;
        if (b.starts_with("WAIT")) { Sleep(DWORD(atoi(b.c_str() + 4))); continue; }  // RL-NX (Stage200): WAIT<ms>
        int k = 0; while (k < 8 && b != names[k]) k++;
        if (k == 8) rt::fatal("R2_MENU_SCRIPT: unknown button %s", b.c_str());
        rt::hotkeys::s_padEdge[k] = true;
        for (int w = 0; w < 200 && rt::hotkeys::s_padEdge[k]; w++) Sleep(10);
        Sleep(120);
        printf("[menu-draw] step %d %s\n", swdk::g_menuStep, b.c_str());
        for (int f = 0; f < 4; f++) rl_nx_menu_draw();                     // RL-NX (Stage202): some frames, as the console draws them
        swdk::g_menuDump = true; rl_nx_menu_draw(); swdk::g_menuDump = false;
        if (!swdk::g_menuShown.empty()) rl_nx_menu_print();
        rl_nx_fps_draw(50 + swdk::g_menuStep / 2);  // RL-NX (Stage203): the same number twice, then the next
        swdk::g_menuStep++;
    }
    if (const char* d = getenv("R2_FONT_DUMP")) {  // RL-NX (Stage202): the captured fonts, for the offline menu pictures (local only)
        for (int k = 0; k < rlnx::menu_font::kFonts; k++) {
            const auto& f = rlnx::menu_font::g_fonts[k];
            if (!f.ready.load()) { printf("[menu-draw] font %d not there\n", k); continue; }
            FILE* o = _wfopen(std::filesystem::path(std::string(d) + "/font" + std::to_string(k) + ".bin").c_str(), L"wb");
            const int head[4] = {f.lineHeight, f.width, f.height, int(f.pairs.size())};
            fwrite(head, 4, 4, o); fwrite(f.glyphs, sizeof f.glyphs[0], 128, o); fwrite(f.pairs.data(), sizeof f.pairs[0], f.pairs.size(), o); fwrite(f.cover.data(), 1, f.cover.size(), o); fclose(o);
        }
    }
    printf("[menu-draw] end\n"); fflush(stdout);
}
int main(int argc, char** argv) {
    if (argc < 3) { printf("rlnx_pc <disc image> <settings.cfg> [KEY=VALUE...]\n"); return 2; }
    setvbuf(stdout, nullptr, _IOFBF, 1 << 16);
    // the options go through the console's settings file, whose rows (PERF LOG ...) are read from there only
    FILE* saved = fopen("sdmc:/switch/RogueLeader-NX/config/settings.cfg", "w");
    const auto set = [&](char* p) {
        char* eq = strchr(p, '=');
        if (*p == '#' || !eq) return;
        if (saved) fprintf(saved, "%s\n", p);
        *eq = 0; _putenv_s(p, eq + 1);
    };
    if (FILE* f = fopen(argv[2], "r")) {
        static char line[16384];
        while (fgets(line, sizeof line, f)) { line[strcspn(line, "\r\n")] = 0; set(line); }
        fclose(f);
    }
    for (int i = 3; i < argc; i++) set(argv[i]);
    if (saved) fclose(saved);
    printf("RogueLeader-NX pctest, build %s %s\n", __DATE__, __TIME__);
    timeBeginPeriod(1);
    rlPcThread("Main thread");
#ifdef RL_NX_PCPROFILE // built with -fprofile-instr-generate: exact counts for the console build's PGO, rewritten every 10 s
    if (static const char* out; (out = getenv("R2_PROFRAW")) != nullptr) std::thread([] { static const std::string part = std::string(out) + ".part"; // the program is killed at its time limit: never leave half a file
        __llvm_profile_set_filename(part.c_str()); for (;;) { Sleep(10000); __llvm_profile_write_file(); MoveFileExA(part.c_str(), out, MOVEFILE_REPLACE_EXISTING); } }).detach();
#endif
    if (const char* e = getenv("R2_SAMPLE")) {  // several names: "a,b"; each writes R2_SAMPLE_FILE.<name>
        static std::vector<std::string> names; std::string all = e;
        for (size_t i = 0; i <= all.size();) { size_t j = all.find(',', i); if (j == all.npos) j = all.size(); names.push_back(all.substr(i, j - i)); i = j + 1; }
        for (const auto& n : names) std::thread(sampler, n.c_str()).detach();
    }
    if (const char* e = getenv("R2_MENU_SCRIPT")) std::thread(menuScript, e).detach();
    rt::gfx::menuLoadPrefs();
    rt::meterInit(); rt::detInit(); rt::oracleInit();
    rt::gfx::menuApplyBootPrefs();
    rt::eventsInit();
    rt::clockInit();  // RL-NX (Stage193)
    if (const char* e = getenv("R2_ALL_CRAFT"); e && *e == '1') rt::settings::get().allCraft = true;  // RL-NX (Stage193): every craft in the hangar (tests)
    if (!rt::memInit()) rt::fatal("could not reserve the guest address space");
    rt::tableInit();
    if (!rt::discOpen(argv[1])) rt::fatal("cannot open the disc image %s", argv[1]);
    if (getenv("R2_MENU_SCRIPT")) {  // RL-NX (Stage204): the loading screen, as main_switch.cpp and deko/device.cpp do it
        if (!getenv("R2_NO_DISC_FONTS")) rlnx::menu_font::loadFromDisc();
        for (const float q : {0.0f, 0.35f, 0.80f}) rl_nx_boot_draw(q, q == 0 ? "STARTING" : q < 0.6f ? "FIRST START: UNPACKING SHADERS" : "PREPARING GRAPHICS", nullptr);
        rl_nx_boot_end();
        rl_nx_boot_end();
    }
    rt::Ctx* boot = nullptr;
    rt::threadsInit(boot);
    const rt::u32 entry = rt::bootDiscSwitch();
    rt::gfx::switchInit(); rt::audio::init(); rt::hwInit();
    boot->msr = 0x2032;
    rt::threadsRun(entry);
}
