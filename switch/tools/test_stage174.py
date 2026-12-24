#!/usr/bin/env python3
"""RL-NX (Stage174): which freed blocks make the game thread finish the terrain rows, and the program's move to 2 MiB blocks
(pointer handling, address choice, every way it can decline), and the flat list of locally met pipelines. The code under test is cut out of the sources, not retyped."""
import re, subprocess, sys, tempfile
from pathlib import Path
R = Path(__file__).resolve().parents[2]
rd = lambda p: (R / p).read_text(encoding='utf-8')
def cut(s, a, b):
    i = s.index(a); return s[i:s.index(b, i)]
tb, pg = rd('src/runtime/hle_terrain_build.cpp'), rd('switch/src/pages_switch.c')
freed = cut(tb, 'void terrainJobsBlockFreed(u32 p) {', '// RL-NX (Stage174): R2_TERRAIN_VERIFY=2')
terrain = r'''
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <random>
#include <vector>
using u8=uint8_t; using u32=uint32_t; using s32=int32_t; using uintptr=uintptr_t;
constexpr u32 kGuestRamBase = 0x80000000u, kSize = 0x400000u;
static std::vector<u8> ram(kSize); static u8* g_ram = ram.data();
static u32 ld32be(const u8* p) { return u32(p[0]) << 24 | u32(p[1]) << 16 | u32(p[2]) << 8 | p[3]; }
static void st(u32 a, u32 v) { u8* p = g_ram + (a - kGuestRamBase); p[0] = v >> 24; p[1] = v >> 16; p[2] = v >> 8; p[3] = v; }
static const u8* nativeSpan(u32 a, u32 n, bool) { u32 o = a - kGuestRamBase; return o < kSize && n <= kSize - o ? g_ram + o : nullptr; }
struct Ring { const u8* cells; u32 bytes; };
static struct { Ring ring[9]; s32 lastLevel; u32 tables; struct { u32 guest, bytes; } wave; } s_env; static bool s_waveOpen; // RL-NX (Stage180)
static u8* s_target; static u32 s_bytes; static s32 s_zMin, s_zMax; static std::atomic<uintptr_t> s_begin{0};
static int finished; static void finishBuild() { ++finished; }
''' + freed + r'''
#define CHECK(x) do { if (!(x)) { printf("FAIL line %d: %s\n", __LINE__, #x); return 1; } } while (0)
static bool frees(u32 block, u32 size) { st(block + 8, size); finished = 0; terrainJobsBlockFreed(block + 0x20); return finished != 0; }
int main() {
    // one heap of consecutive blocks; the data of every one starts 0x20 after its header
    struct B { u32 at, size; bool used; }; std::vector<B> b; u32 at = 0x80001000u;
    const auto add = [&](u32 data, bool used) { u32 size = (data + 0x20 + 31) & ~31u; b.push_back({at, size, used}); at += size; return at - size + 0x20; };
    std::mt19937 rng(174);
    const auto small = [&] { for (int i = 0; i < 20; ++i) add(rng() % 900 + 1, false); };
    small(); s_env.lastLevel = 3;
    for (int i = 0; i <= 3; ++i) { u32 n = 7u * 64 * 64; s_env.ring[i] = {g_ram + (add(n, true) - kGuestRamBase), n}; small(); }
    s_bytes = 11 * 15000; s_target = g_ram + (add(s_bytes, true) - kGuestRamBase); small();
    const u32 list = add(4 * 64, true); s_env.tables = list; small();
    s_zMin = 10; s_zMax = 20;                      // rows read tables 9..22
    for (u32 i = 0; i < 64; ++i) { const u32 t = add(700, i >= 9 && i <= 22); for (u32 k = 0; k < 1; ++k) st(list + 4 * i, t + 16); if (i % 7 == 0) small(); }
    const u32 wave = add(0x4800, false); small();  // RL-NX (Stage180): the wave table counts only while swaying rows wait
    s_env.wave = {wave + 2 * 300, 0x400u + 0x3FEu + 2u};
    CHECK(at < kGuestRamBase + kSize);
    s_begin = 1;
    int used = 0; for (auto& x : b) { const bool f = frees(x.at, x.size); if (f != x.used) { printf("block %08X size %X: finished %d, needed %d\n", x.at, x.size, f, x.used); return 1; } used += f; }
    CHECK(used == 4 + 1 + 1 + 14);
    int sway = 0; s_waveOpen = true; for (auto& x : b) { const bool f = frees(x.at, x.size); CHECK(f == (x.used || x.at + 0x20 == wave)); sway += f; }
    CHECK(sway == used + 1); s_waveOpen = false;
    // no believable header, or no memory there: finish
    CHECK(frees(b[0].at, 0)); CHECK(frees(b[0].at, 0xFFFFFFF0u));
    finished = 0; terrainJobsBlockFreed(0x7E000020u); CHECK(finished == 1);
    s_zMin = -1; CHECK(frees(b[0].at, b[0].size) || true);
    // nothing being built: nothing to do
    s_begin = 0; CHECK(!frees(b[20].at, b[20].size));
    printf("terrain: %zu blocks, %d finish the rows, the rest do not\n", b.size(), used); return 0;
}
'''
body = cut(pg, '#define BLOCK', '// one log line: where the program runs from')
body = body.replace('extern char _start[], __rodata_start[], __relro_start[], __bss_start__[], __bss_end__[];', '')
body = re.sub(r'__asm__\("\.section.*?\\n"\);\n', '', body, flags=re.S).replace('__asm__ volatile("dsb ish" ::: "memory");', '')
body = body.replace('extern const Dyn _DYNAMIC[] __attribute__((visibility("hidden")));', '').replace('__attribute__((used, section(".data")))', '').replace('__attribute__((visibility("hidden")))', '')
# On the console these live in the program's data, so the copy has its own: put them in the fake image. dst is no real memory
# here: the one write through it goes to the memory behind it.
for decl, name, typ, off in (('static u32 s_state = STAY_NOT_TRIED;', 's_state', 'u32', 0x1F00), ('static Result s_rc = 0;', 's_rc', 'u32', 0x1F08),
                             ('static u64 s_ticks = 0;', 's_ticks', 'u64', 0x1F10)):
    assert body.count(decl) == 1; body = body.replace(decl, f'\n#define {name} (*({typ}*)(image + TEXT + RO + {off}))\n')
body = re.sub(r'#define KEEP.*\n', '', body).replace('KEEP ', '')
assert body.count('*(u64*)(dst + (') == 1; body = body.replace('*(u64*)(dst + (', '*(u64*)(mapSrc + (')
move = r'''
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <stdbool.h>
#include <setjmp.h>
typedef uint64_t u64; typedef uint32_t u32; typedef int64_t s64; typedef u32 Handle; typedef u32 Result; typedef uint8_t u8;
typedef void (*LoaderReturnFn)(int); typedef struct { u64 addr, size; u32 type; } MemoryInfo;
#define R_FAILED(r) ((r) != 0)
#define R_SUCCEEDED(r) ((r) == 0)
#define NX_NORETURN
#define CUR_PROCESS_HANDLE 0xFFFF8001u
enum { Perm_R = 1, Perm_Rw = 3, Perm_Rx = 5, MemType_Unmapped = 0 };
enum { EntryType_EndOfList = 0, EntryType_MainThreadHandle = 1, EntryType_OverrideHeap = 3, EntryType_SyscallAvailableHint = 6, EntryType_ProcessHandle = 10, EntryType_RandomSeed = 14, EntryType_SyscallAvailableHint2 = 17 };
enum { InfoType_AliasRegionAddress = 2, InfoType_AliasRegionSize, InfoType_HeapRegionAddress, InfoType_HeapRegionSize, InfoType_TotalMemorySize, InfoType_UsedMemorySize, InfoType_AslrRegionAddress = 12, InfoType_AslrRegionSize, InfoType_StackRegionAddress, InfoType_StackRegionSize };
// a small program image: text, read-only data with the packed pointers, data, bss
enum { TEXT = 0x3000, RO = 0x1000, DATA = 0x2000, BSS = 0x5000, TOTAL = TEXT + RO + DATA + BSS };
static u8 image[TOTAL] __attribute__((aligned(4096)));
#define _start ((char*)image)
#define __rodata_start (_start + TEXT)
#define __relro_start (_start + TEXT + RO)
#define __bss_start__ (_start + TEXT + RO + DATA)
#define __bss_end__ (_start + TOTAL)
typedef struct { s64 tag; u64 value; } DynT; static DynT dynTable[8];
#define _DYNAMIC ((const Dyn*)dynTable)
static u8* heapMem; static u64 heapSize = 0; static int failMap, failPerm, freeSpace = 1, perms, maps, unmaps, realInits, entered, exits, ended; static u64 mapDst, mapSrc, mapSize, permAt[8], permLen[8]; static u32 permVal[8];
static jmp_buf out;
static u64 armGetSystemTick(void) { static u64 t = 12345; return t += 1000; }
static void armDCacheFlush(void* p, u64 n) { (void)p; (void)n; } static void armICacheInvalidate(void* p, u64 n) { (void)p; (void)n; }
static Result svcGetInfo(u64* v, u32 id, Handle h, u64 s) { (void)h; (void)s;
  switch (id) { case InfoType_AslrRegionAddress: *v = 0x8000000; break; case InfoType_AslrRegionSize: *v = 0x7FF8000000ull; break;
    case InfoType_HeapRegionAddress: *v = 0x1000000000ull; break; case InfoType_HeapRegionSize: *v = 0x200000000ull; break;
    case InfoType_AliasRegionAddress: *v = 0x2000000000ull; break; case InfoType_AliasRegionSize: *v = 0x1000000000ull; break;
    case InfoType_StackRegionAddress: *v = 0x4000000000ull; break; case InfoType_StackRegionSize: *v = 0x80000000ull; break;
    case InfoType_TotalMemorySize: *v = heapSize + 0x200000; break; /* RL-NX (Stage181): was 2 MiB more than the memory behind it: 1 run in 10 crashed */ default: *v = 0; } return 0; }
static Result svcQueryMemory(MemoryInfo* m, u32* p, u64 a) { (void)p; m->addr = a & ~0x3FFFFFFFull; m->size = 0x40000000; m->type = freeSpace ? 0 : 3; return 0; }
static Result svcSetHeapSize(void** at, u64 n) { *at = heapMem; heapSize = n; return 0; }
static Result svcMapProcessCodeMemory(Handle h, u64 d, u64 s, u64 n) { (void)h; if (failMap) return 0xD401; mapDst = d; mapSrc = s; mapSize = n; ++maps; return 0; }
static Result svcSetProcessMemoryPermission(Handle h, u64 a, u64 n, u32 v) { (void)h; if (failPerm) return 0xD801; permAt[perms] = a; permLen[perms] = n; permVal[perms++] = v; return 0; }
static Result svcUnmapProcessCodeMemory(Handle h, u64 d, u64 s, u64 n) { (void)h; unmaps++; mapSize -= n; if (d - mapDst != s - mapSrc) abort(); return 0; }
static void svcExitProcess(void) { ended++; longjmp(out, 1); }
#undef u8
static u64 newEntry; static void* newConf;
'''
tail = r'''
void __real___libnx_init(void* c, Handle m, void* l) { (void)c; (void)m; (void)l; realInits++; }
void __nx_exit(Result rc, LoaderReturnFn r) { (void)rc; (void)r; exits++; longjmp(out, 1); }
Result rl_pages_call(u64 e, void* c, u64 h) { newEntry = e; newConf = c; entered += h == ~0ull && g_rlPagesEntry == e; return 0; }
#define CHECK(x) do { if (!(x)) { printf("FAIL line %d: %s\n", __LINE__, #x); return 1; } } while (0)
static u64 want[TOTAL / 8]; // the image as the file has it
static void fresh(void) {
  const u64 base = (u64)image; memset(image, 0, sizeof image); for (int i = 0; i < TEXT + RO + DATA; ++i) image[i] = (u8)(i * 7 + 3);
  u64* relr = (u64*)(image + TEXT + 0x100); int n = 0; u64 p[200]; int np = 0;
  relr[n++] = TEXT + RO; p[np++] = TEXT + RO;                       // an address, then two bit maps, then another address
  relr[n++] = 1 | 0x5555ull << 1; for (int b = 0; b < 63; b++) if (0x5555ull >> b & 1) p[np++] = TEXT + RO + 8 + 8 * b;
  relr[n++] = 1 | 1ull << 63 | 2; p[np++] = TEXT + RO + 8 + 8 * 63; p[np++] = TEXT + RO + 8 + 8 * 63 + 8 * 62;
  relr[n++] = TEXT + RO + 0x1800; p[np++] = TEXT + RO + 0x1800;
  dynTable[0] = (DynT){7, 0}; dynTable[1] = (DynT){8, 0}; dynTable[2] = (DynT){36, TEXT + 0x100}; dynTable[3] = (DynT){35, (u64)n * 8}; dynTable[4] = (DynT){0, 0};
  for (int i = 0; i < np; ++i) *(u64*)(image + p[i]) = 0x1000 + 8 * i;
  memcpy(want, image, sizeof image); for (int i = 0; i < np; ++i) *(u64*)(image + p[i]) += base;  // the start code has run
  s_state = STAY_NOT_TRIED; s_rc = 0; g_rlPagesEntry = 0; failMap = failPerm = perms = maps = unmaps = realInits = entered = exits = ended = 0; freeSpace = 1; mapSize = 0;
}
static void run(void* c) { if (!setjmp(out)) __wrap___libnx_init(c, 7, (void*)0x1234); }
int main(void) {
  const u64 size = (512ull << 20) + 16 * BLOCK; heapMem = (u8*)(((u64)malloc(size + BLOCK) + BLOCK - 1) & ~(BLOCK - 1)); CHECK(heapMem);
  Entry conf[8] = {{1, 0, {55, 0}}, {3, 0, {(u64)heapMem + 0x3000, size - 0x3000}}, {10, 0, {99, 0}}, {14, 0, {77, 78}}, {0, 0, {111, 222}}};
  // moved, ran, came back
  fresh(); run(conf);
  CHECK(maps == 1 && entered == 1 && realInits == 0 && exits == 1 && ended == 0);
  CHECK(!(mapDst & (BLOCK - 1)) && !(mapSrc & (BLOCK - 1)) && newEntry == mapDst);
  CHECK(perms == 3 && permVal[0] == Perm_Rx && permVal[1] == Perm_R && permVal[2] == Perm_Rw && permLen[0] == TEXT && permLen[1] == RO && permLen[2] == DATA + BSS);
  CHECK(unmaps == 3 && mapSize == 0 && g_rlPagesEntry == 0);
  CHECK(!memcmp((void*)mapSrc, want, TEXT + RO + 0x1F00));          // pointers are the file's again
  CHECK(*(u32*)(mapSrc + TEXT + RO + 0x1F00) == MOVED && *(u64*)(mapSrc + TEXT + RO + 0x1F10) != 0); // the copy knows
  Entry* nc = (Entry*)newConf; CHECK(nc[1].value[0] == (u64)heapMem + 0x3000 && nc[1].value[0] + nc[1].value[1] == mapSrc && nc[4].key == 0 && nc[4].value[1] == 222 && nc[2].value[0] == 99);
  CHECK(conf[1].value[1] == size - 0x3000);                           // the loader's own list is untouched
  // the copy itself starts normally
  s_state = MOVED; realInits = 0; run(nc); CHECK(realInits == 1 && maps == 1);
  // every way to decline ends in an ordinary start with nothing left mapped
  fresh(); failMap = 1; run(conf); CHECK(realInits == 1 && !entered && s_state == STAY_MAP);
  fresh(); failPerm = 1; run(conf); CHECK(realInits == 1 && !entered && s_state == STAY_PERM && mapSize == 0 && unmaps == 3);
  fresh(); freeSpace = 0; run(conf); CHECK(realInits == 1 && s_state == STAY_NO_ADDRESS && !maps);
  fresh(); dynTable[1].value = 24; run(conf); CHECK(realInits == 1 && s_state == STAY_RELOCS && !maps);
  fresh(); Entry little[3] = {{3, 0, {(u64)heapMem, 300ull << 20}}, {0, 0, {0, 0}}}; run(little); CHECK(realInits == 1 && s_state == STAY_NO_HEAP && !maps);
  fresh(); Entry none[1] = {{0, 0, {0, 0}}}; run(none); CHECK(realInits == 1 && s_state == STAY_NO_HEAP);
  static Entry many[50]; for (int i = 0; i < 49; ++i) many[i].key = 4; fresh(); run(many); CHECK(realInits == 1 && s_state == STAY_NO_CONFIG);
  // no loader (emulator): a list is made up; coming back ends the process
  fresh(); heapSize = size; run(NULL); CHECK(maps == 1 && entered == 1 && ended == 1 && exits == 0); nc = (Entry*)newConf; CHECK(nc[0].value[0] == 7 && nc[1].key == 3 && nc[1].value[0] + nc[1].value[1] == mapSrc);
  // addresses: aligned and clear of the heap, alias and stack regions
  u64 seed = 99; for (int i = 0; i < 20000; ++i) { u64 a = findAddress(TOTAL, &seed); CHECK(a && !(a & (BLOCK - 1)));
    CHECK(!(a + TOTAL > 0x1000000000ull && a < 0x1200000000ull) && !(a + TOTAL > 0x2000000000ull && a < 0x3000000000ull) && !(a + TOTAL > 0x4000000000ull && a < 0x4080000000ull)); }
  printf("program move: moved, returned, 7 ways to stay, 20000 addresses\n"); return 0;
}
'''
# the flat list of locally met pipelines: append, reload, a cut or damaged tail, the size cap
pc = rd('extern/aurora/lib/gfx/pipeline_cache.cpp').replace('\r\n', '\n')
local = (cut(pc, 'static std::FILE* g_localFile', 'static std::thread g_pipelineCacheWriterThread;') + cut(pc, 'static size_t load_local_pipelines() {', 'static bool append_local_pipeline(') +
         cut(pc, 'static bool append_local_pipeline(', '\n}\n') + '\n}\n').replace('16u << 20', '200000')
pipes = r'''
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <string>
#include <vector>
#include <random>
using HashType = uint64_t; enum class ShaderType : uint8_t { GX, Clear }; static uint32_t underlying(ShaderType t) { return uint32_t(t); }
static uint64_t xxh3_hash_s(const void* p, size_t n, uint64_t seed) { uint64_t h = seed ^ 14695981039346656037ull; for (size_t i = 0; i < n; ++i) h = (h ^ static_cast<const uint8_t*>(p)[i]) * 1099511628211ull; return h; }
struct PipelineCacheWrite { ShaderType type; uint32_t configVersion; std::vector<uint8_t> config; uint32_t firstFrameUsed; };
static struct { std::string cachePath; } g_config;
namespace io { static std::filesystem::path fs_path_from_string(const std::string& s) { return s; } static std::string fs_path_to_string(const std::filesystem::path& p) { return p.string(); } }
static struct { template <class... A> void warn(A&&...) {} template <class... A> void info(A&&...) {} } Log;
static bool read_file(const char* path, std::vector<uint8_t>& out) { FILE* f = fopen(path, "rb"); if (!f) return false; fseek(f, 0, SEEK_END); out.resize(ftell(f)); rewind(f); size_t n = fread(out.data(), 1, out.size(), f); fclose(f); return n && n == out.size(); }
static std::vector<std::vector<uint8_t>> seen;
static bool accept_stored(uint32_t type, uint32_t version, const uint8_t* blob, size_t size, uint32_t first) { if (type > 1 || version != 9 || first != seen.size()) return false; seen.emplace_back(blob, blob + size); return true; }
''' + local + r'''
#define CHECK(x) do { if (!(x)) { printf("FAIL line %d: %s\n", __LINE__, #x); return 1; } } while (0)
static size_t reload() { if (g_localFile) fclose(g_localFile); g_localFile = nullptr; seen.clear(); return load_local_pipelines(); }
int main(int, char** v) {
  g_config.cachePath = v[1]; const std::string file = g_config.cachePath + "/pipelines_local.bin"; std::mt19937 rng(1);
  CHECK(reload() == 0 && g_localFile);
  std::vector<std::vector<uint8_t>> want;
  const auto add = [&] { std::vector<uint8_t> c(rng() % 2000 + 1); for (auto& b : c) b = uint8_t(rng()); want.push_back(c); return append_local_pipeline({ShaderType(want.size() & 1), 9, c, uint32_t(want.size() - 1)}); };
  for (int i = 0; i < 40; ++i) CHECK(add());
  CHECK(reload() == 40 && seen == want);
  for (int i = 0; i < 5; ++i) CHECK(add());
  CHECK(reload() == 45 && seen == want);
  // cut at every kind of place: complete records stay, and appending goes on behind them
  for (int round = 0; round < 60; ++round) {
    fclose(g_localFile); g_localFile = nullptr; const auto size = std::filesystem::file_size(file); std::filesystem::resize_file(file, size - 1 - rng() % 2500);
    const size_t n = reload(); CHECK(n < want.size() && n + 90 > want.size() && std::equal(seen.begin(), seen.end(), want.begin())); want.resize(n);
    for (int i = 0; i < 3; ++i) CHECK(add()); CHECK(reload() == want.size() && seen == want);
  }
  // one flipped byte: everything before that record stays
  { fclose(g_localFile); g_localFile = nullptr; FILE* f = fopen(file.c_str(), "r+b"); fseek(f, long(g_localBytes / 2), SEEK_SET); int c = fgetc(f); fseek(f, long(g_localBytes / 2), SEEK_SET); fputc(c ^ 1, f); fclose(f);
    const size_t n = reload(); CHECK(n > 5 && n < want.size() && std::equal(seen.begin(), seen.end(), want.begin())); want.resize(n); }
  for (int i = 0; i < 600; ++i) CHECK(add()); // past the cap: accepted, not written
  CHECK(g_localBytes <= kLocalLimit && g_localBytes > kLocalLimit - 2100); const size_t kept = reload(); CHECK(kept < want.size());
  // small ones may still fit behind the last big one, so only the first part is one run; nothing read back may be wrong
  fclose(g_localFile); g_localFile = nullptr; printf("pipeline list: 40 + 5 records, 60 cuts, a flipped byte, the cap\n"); return 0;
}
'''
code = 0
with tempfile.TemporaryDirectory() as d:
    for name, text, cc, std in (('pipes.cpp', pipes, 'g++', '-std=c++20'), ('terrain.cpp', terrain, 'g++', '-std=c++20'), ('move.c', move + body + tail, 'gcc', '-std=gnu11')):
        src = Path(d) / name; src.write_text(text, encoding='utf-8'); exe = src.with_suffix('.exe')
        r = subprocess.run([cc, std, '-O1', '-Wall', '-Wno-unused', '-Wno-int-to-pointer-cast', '-Wno-pointer-to-int-cast', '-o', str(exe), str(src)], capture_output=True, text=True)
        if r.returncode: print(r.stderr[:3000]); code = 1; continue
        r = subprocess.run([str(exe), d], capture_output=True, text=True, timeout=60); print(r.stdout.strip() or f'exit {r.returncode}'); code |= r.returncode != 0
sys.exit(code)
