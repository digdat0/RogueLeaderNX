"""RL-NX Stage 196: the restart after an update. A freed block that something wrote into (LOGS 12302026-204546) is found by the heap check
and cannot stop the restart any more; the disc reader thread ends."""
from pathlib import Path
import re, subprocess, tempfile

root = Path(__file__).resolve().parents[2]
rd = lambda p: (root / p).read_text(encoding="utf-8")
hw, leave = rd("src/runtime/hw/hw.cpp"), rd("switch/src/relaunch_switch.cpp")
reader = hw[hw.index("struct DiAsyncReader {"):hw.index("} s_diAsync;")] + "} s_diAsync;"
reader = re.sub(r"#if defined\(__SWITCH__\)\n.*?#endif\n", "", reader, flags=re.S)
body = leave[leave.index("rlnxRelaunchTeardown(void) {"):]
at = [body.index(x) for x in ("rl_heap_begin_exit()", "rt::discReaderShutdown()", "aurora_shutdown()", "kartpad_end_threads()", "kartpad_exit_to_loader()")]
assert at == sorted(at)

heap = r"""
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
void* t_malloc(size_t); void t_free(void*); void* t_calloc(size_t, size_t); void* t_realloc(void*, size_t); void* t_memalign(size_t, size_t);
size_t t_malloc_usable_size(void*); void rl_heap_begin_exit(void); long rl_heap_check(uint64_t*);
int rl_log_extra_on; static char* top; static char* base;
void* sbrk(ptrdiff_t n) { if (!base) base = top = (char*)(((uintptr_t)malloc(400u << 20) + 4095) & ~(uintptr_t)4095); char* p = top; top += n; return p; }
#define CHECK(x) do { if (!(x)) { printf("line %d: %s\n", __LINE__, #x); fflush(stdout); _Exit(1); } } while (0)
int main(int argc, char** argv) {
    enum { N = 3000 }; static char* p[N]; static size_t n[N]; uint64_t bad[17]; unsigned r = 7;
    char* q[40]; for (int i = 0; i < 40; ++i) { q[i] = t_malloc(24000 + 200 * i); t_malloc(2000); }  // side by side in the empty heap, never merged
    for (int round = 0; round < 60000; ++round) {      // an ordinary busy heap: never reported
        const int i = (r = r * 1103515245u + 12345u) / 65536u % N;
        if (p[i]) { for (size_t k = 0; k < n[i]; k += 97) CHECK(p[i][k] == (char)i); t_free(p[i]); p[i] = 0; }
        else { n[i] = 1 + (r >> 8) % (r & 64 ? 40000 : 900); p[i] = t_malloc(n[i]); memset(p[i], i, n[i]); }
        if (round % 5000 == 0) CHECK(rl_heap_check(bad) > 0);
    }
    for (int i = 0; i < 40; i += 2) t_free(q[i]);
    CHECK(rl_heap_check(bad) > 0);
    if (argc > 2) for (int i = 0; i < 40; i += 2) *(uint64_t*)(q[i] + 24) = *(uint64_t*)(q[i] + 16) = 0x04006b13000006b8ull; // the bytes of the crash
    if (argc > 2) { CHECK(rl_heap_check(bad) == -1 && bad[2] == 6 && bad[7] == 0x04006b13000006b8ull && bad[0] + 16 >= (uintptr_t)q[0]); }
    if (argc > 1 && argv[1][0] == 'n') rl_heap_begin_exit();
    char* old = q[1]; memset(old, 5, 24200);
    for (int i = 1; i < 40; i += 2) if (i > 1) t_free(q[i]);
    for (int i = 0; i < N; ++i) if (p[i]) { CHECK(p[i][0] == (char)i); t_free(p[i]); }
    static char* a[4000];
    for (int i = 0; i < 4000; ++i) { const size_t s = 1 + (i * 7919u) % 30000; a[i] = i % 3 ? t_malloc(s) : t_memalign(i % 2 ? 64 : 4096, s);
        CHECK(a[i] && ((uintptr_t)a[i] & 15) == 0 && (i % 3 || ((uintptr_t)a[i] & (i % 2 ? 63 : 4095)) == 0) && t_malloc_usable_size(a[i]) >= s); memset(a[i], i, t_malloc_usable_size(a[i])); }
    for (int i = 0; i < 4000; ++i) { CHECK(a[i][0] == (char)i && a[i][t_malloc_usable_size(a[i]) - 1] == (char)i); if (i & 1) t_free(a[i]); }
    old = t_realloc(old, 90000); CHECK(old && old[0] == 5 && old[24199] == 5);
    char* z = t_calloc(300, 70); for (int i = 0; i < 21000; ++i) CHECK(z[i] == 0);
    puts("ok"); fflush(stdout); _Exit(0);
}
"""
shim = r"""
#pragma once
#include <stdint.h>
typedef uint32_t u32; typedef uint64_t u64; typedef uint32_t Mutex; typedef struct { u64 addr; } MemoryInfo;
#define R_SUCCEEDED(x) ((x) == 0)
static inline void mutexInit(Mutex* m) { *m = 0; } static inline void mutexLock(Mutex* m) { *m = 1; }
static inline void mutexUnlock(Mutex* m) { *m = 0; } static inline int mutexTryLock(Mutex* m) { *m = 1; return 1; }
static inline int svcQueryMemory(MemoryInfo* a, u32* b, u64 c) { a->addr = 0; return 0; }
"""
disc = r"""
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstring>
#include <mutex>
#include <thread>
#include <vector>
using u8 = uint8_t; using u32 = uint32_t; using u64 = uint64_t;
std::atomic<int> reads{0};
bool discRead(u64, u8* d, u32 n) { std::this_thread::sleep_for(std::chrono::milliseconds(60)); memset(d, 9, n); ++reads; return true; }
""" + reader + r"""
int main(int argc, char**) {
    if (argc > 1 && (!s_diAsync.stop() || s_diAsync.started)) return 1;   // never used: nothing to end
    s_diAsync.submit(0, 64);
    if (argc > 1) { std::this_thread::sleep_for(std::chrono::milliseconds(200)); }
    else std::this_thread::sleep_for(std::chrono::milliseconds(15));       // in the middle of a read
    if (!s_diAsync.stop()) return 2;
    return reads.load() == 1 ? 0 : 3;
}
"""
with tempfile.TemporaryDirectory(ignore_cleanup_errors=True) as t:
    d = Path(t); (d / "sys").mkdir()
    (d / "switch.h").write_text(shim); (d / "sys/reent.h").write_text("#pragma once\nstruct _reent;\n")
    (d / "heap.c").write_text(heap); (d / "disc.cpp").write_text(disc)
    names = "malloc free calloc realloc reallocf memalign aligned_alloc posix_memalign valloc pvalloc cfree malloc_usable_size".split()
    # the PC's own headers first, then as on the console: no Windows, and our names beside the C library's
    (d / "pre.h").write_text("".join(f"#include <{h}.h>\n" for h in ("stddef", "stdlib", "string", "unistd", "errno", "stdio", "time")) + "#undef _WIN32\n#undef WIN32\n"
                             "#define __thread _Thread_local\nvoid* sbrk(ptrdiff_t);\n" + "".join(f"#undef {n}\n#define {n} t_{n}\n" for n in names))
    subprocess.run(["gcc", "-O1", "-w", "-c", "-I", str(d), "-I", str(root / "switch/src"), "-include", str(d / "pre.h"), "-o", str(d / "m.o"), str(root / "switch/src/malloc_switch.c")], check=True)
    subprocess.run(["gcc", "-O1", "-w", "-o", str(d / "heap.exe"), str(d / "heap.c"), str(d / "m.o")], check=True)
    subprocess.run(["g++", "-std=c++20", "-O1", "-w", "-o", str(d / "disc.exe"), str(d / "disc.cpp")], check=True)
    run = lambda *a: subprocess.run([str(d / a[0]), *a[1:]], capture_output=True, text=True, timeout=40)
    for args in (["old"], ["new"], ["new", "damaged"]):
        r = run("heap.exe", *args); assert r.returncode == 0 and "ok" in r.stdout, (args, r.returncode, r.stdout)
    r = run("heap.exe", "old", "damaged"); assert r.returncode != 0 and "line" not in r.stdout, "the old way out should crash here"
    for args in ([], ["idle"]):
        r = run("disc.exe", *args); assert r.returncode == 0, (args, r.returncode)
print("Stage 196: ok")
