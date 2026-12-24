// RL-NX (Stage173): the few libnx names the shared sources use, for the PC test program (implemented in pc_host.cpp).
#pragma once
#include <cstdint>
#include <cstdlib>
#include <string>
#include <io.h>
#include <malloc.h>
extern "C" int __cdecl _mkdir(const char*);  // <direct.h> is shadowed by switch/deko/direct.h
typedef uint32_t Result;
typedef uint32_t Handle;
#define R_FAILED(r) ((r) != 0)
#define R_SUCCEEDED(r) ((r) == 0)
#define CUR_THREAD_HANDLE 0xFFFF8000u
extern "C" {
uint64_t rlPcTick(void);  // 19.2 MHz, as the console's counter, so every tick threshold keeps its meaning
void rlPcSleepNs(int64_t ns);
unsigned rlPcRate(void);
void rlPcSpeed(unsigned rate);  // the clock's speed: menus run fast in scripted tests
uint64_t rlPcThreadTicks(Handle thread);  // CPU time the thread has used, in the same ticks
Handle rlPcThisThread(void);
void rlPcThread(const char* name);  // registers the calling thread for the PERF LOG
int rlPcThreadCore(Handle thread);  // the console core it is pinned to
typedef struct { void* impl; } UEvent;
void ueventCreate(UEvent* e, bool autoclear);
void ueventSignal(UEvent* e);
Result rlPcWait(UEvent* e, uint64_t ns);  // not 0: timed out
}
static inline UEvent* waiterForUEvent(UEvent* e) { return e; }
static inline Result waitSingle(UEvent* e, uint64_t ns) { return rlPcWait(e, ns); }
static inline uint64_t armGetSystemTick(void) { return rlPcTick(); }
static inline uint64_t svcGetSystemTick(void) { return rlPcTick(); }
static inline uint64_t armGetSystemTickFreq(void) { return 19200000ull; }
static inline uint64_t armTicksToNs(uint64_t t) { return t * 625ull / 12ull; }
static inline uint64_t armNsToTicks(uint64_t n) { return n * 12ull / 625ull; }
static inline void svcSleepThread(int64_t ns) { rlPcSleepNs(ns); }
static inline Handle threadGetCurHandle(void) { return rlPcThisThread(); }
static inline uint32_t svcGetCurrentProcessorNumber(void) { return uint32_t(rlPcThreadCore(rlPcThisThread())); }
enum { InfoType_ThreadTickCount, InfoType_ThreadTickCountDeprecated };
template <class T> static inline Result svcGetInfo(T* out, int, Handle h, uint64_t) { *out = rlPcThreadTicks(h); return 0; }
template <class A, class B> static inline Result svcGetThreadCoreMask(A* preferred, B* mask, Handle h) {
    *preferred = A(rlPcThreadCore(h)); *mask = B(1) << *preferred; return 0;
}
enum AppletOperationMode { AppletOperationMode_Handheld, AppletOperationMode_Console };
static inline AppletOperationMode appletGetOperationMode(void) { return AppletOperationMode_Handheld; }
[[noreturn]] static inline void svcExitProcess(void) { _exit(3); }
// newlib names missing from the Windows C library
static inline int setenv(const char* k, const char* v, int) { return _putenv_s(k, v); }
static inline int mkdir(const char* p, int) { return _mkdir(p); }
#ifndef __cpp_lib_pc_aligned
static inline void* aligned_alloc(size_t a, size_t n) { return _aligned_malloc(n, a); }
#endif
