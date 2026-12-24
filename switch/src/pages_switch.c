// RL-NX (Stage174): the program runs from 2 MiB memory blocks.
//
// hbloader maps an NRO at a random address that is only 4 KiB aligned. Its pages come from the heap, which starts on a
// 2 MiB boundary, so address and memory never line up and the kernel has to describe the whole program (45 MiB of code
// and data) with 4 KiB pages. A Cortex-A57 core keeps 48 code and 32 data translations at hand and 1,024 behind them:
// 4 MiB with 4 KiB pages, against 21 MiB of code plus 24 MiB of game memory. The kernel uses 2 MiB blocks by itself
// where address and memory line up.
//
// So before libnx sets anything up, the program copies itself to a 2 MiB aligned piece at the top of the heap, maps that
// piece as code at a 2 MiB aligned address and starts the copy through its normal entry point, as hbloader would. The
// first copy stays mapped (45 MiB): hbloader sends exceptions to it (fastmem_entry.S passes them on through
// g_rlPagesEntry) and expects it to return. When the second one returns (relaunch), its mapping is undone here.
// Any step that fails leaves everything as it was and the program starts in place, as before.
//
// This file runs before the heap, TLS and libc are set up: only plain memory copies and system calls here.
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <switch.h>

#define BLOCK 0x200000ull
#define PAGE_UP(x) (((x) + 0xFFFull) & ~0xFFFull)
#define KEEP __attribute__((used, section(".data"))) /* not .bss: the start code of the copy clears that */

extern char _start[], __rodata_start[], __relro_start[], __bss_start__[], __bss_end__[];
typedef struct { s64 tag; u64 value; } Dyn; /* one entry of the dynamic section (elf.h) */
extern const Dyn _DYNAMIC[] __attribute__((visibility("hidden")));

typedef struct { u32 key, flags; u64 value[2]; } Entry; /* homebrew ABI configuration entry (libnx env.h) */

enum { STAY_NOT_TRIED, MOVED, STAY_NO_CONFIG, STAY_NO_HEAP, STAY_RELOCS, STAY_NO_ADDRESS, STAY_MAP, STAY_PERM };
KEEP __attribute__((visibility("hidden"))) u64 g_rlPagesEntry = 0; /* first copy: where the running copy starts (fastmem_entry.S) */
KEEP static u32 s_state = STAY_NOT_TRIED;                          /* running copy: what happened, for the log */
KEEP static Result s_rc = 0;
KEEP static u64 s_ticks = 0;
static Entry s_conf[40];

void __real___libnx_init(void* ctx, Handle main_thread, void* saved_lr);
void NX_NORETURN __nx_exit(Result rc, LoaderReturnFn retaddr);

// Calls the copy's entry point. It leaves through __nx_exit, which puts sp back and branches to the return address, so to
// this code it is a call that forgets every register but sp.
Result rl_pages_call(u64 entry, void* ctx, u64 handle);
__asm__(".section .text.rl_pages_call,\"ax\",%progbits\n.balign 4\n.global rl_pages_call\n.hidden rl_pages_call\n"
        ".type rl_pages_call,%function\nrl_pages_call:\n"
        "stp x29,x30,[sp,#-96]!\nstp x19,x20,[sp,#16]\nstp x21,x22,[sp,#32]\nstp x23,x24,[sp,#48]\n"
        "stp x25,x26,[sp,#64]\nstp x27,x28,[sp,#80]\n"
        "mov x9,x0\nmov x0,x1\nmov x1,x2\nblr x9\n"
        "ldp x19,x20,[sp,#16]\nldp x21,x22,[sp,#32]\nldp x23,x24,[sp,#48]\nldp x25,x26,[sp,#64]\n"
        "ldp x27,x28,[sp,#80]\nldp x29,x30,[sp],#96\nret\n.size rl_pages_call,.-rl_pages_call\n.text\n");

static bool overlaps(u64 a, u64 size, u32 infoAddr, u32 infoSize) {
    u64 start = 0, len = 0;
    if (R_FAILED(svcGetInfo(&start, infoAddr, CUR_PROCESS_HANDLE, 0)) || R_FAILED(svcGetInfo(&len, infoSize, CUR_PROCESS_HANDLE, 0)))
        return true;
    return a < start + len && start < a + size;
}
// a free 2 MiB aligned address for size bytes, with free space around it; 0 = none found
static u64 findAddress(u64 size, u64* seed) {
    u64 region = 0, len = 0;
    if (R_FAILED(svcGetInfo(&region, InfoType_AslrRegionAddress, CUR_PROCESS_HANDLE, 0)) ||
        R_FAILED(svcGetInfo(&len, InfoType_AslrRegionSize, CUR_PROCESS_HANDLE, 0)) || len < size + 4 * BLOCK) return 0;
    for (int i = 0; i < 512; i++) {
        *seed ^= *seed << 13; *seed ^= *seed >> 7; *seed ^= *seed << 17;
        const u64 a = (region + BLOCK + *seed % (len - size - 3 * BLOCK) + BLOCK - 1) & ~(BLOCK - 1);
        if (overlaps(a, size, InfoType_HeapRegionAddress, InfoType_HeapRegionSize) ||
            overlaps(a, size, InfoType_AliasRegionAddress, InfoType_AliasRegionSize) ||
            overlaps(a, size, InfoType_StackRegionAddress, InfoType_StackRegionSize)) continue;
        MemoryInfo mi; u32 page;
        if (R_FAILED(svcQueryMemory(&mi, &page, a)) || mi.type != MemType_Unmapped) continue;
        if (mi.addr + 0x10000 <= a && a + size + 0x10000 <= mi.addr + mi.size) return a;
    }
    return 0;
}
// The start code has already added this copy's address to every pointer in its data. The new copy's start code adds its own
// address, so take the old one out again. Only the packed relative form exists in this program; anything else: do not move.
static bool plainPointers(char* copy, u64 base) {
    const u64* relr = NULL; u64 relrSize = 0;
    for (const Dyn* d = _DYNAMIC; d->tag; d++) {
        if (d->tag == 8 /* DT_RELASZ */ && d->value) return false;
        if (d->tag == 18 /* DT_RELSZ */ && d->value) return false;
        if (d->tag == 36 /* DT_RELR */) relr = (const u64*)(base + d->value);
        if (d->tag == 35 /* DT_RELRSZ */) relrSize = d->value;
    }
    if (!relr || !relrSize) return false;
    u64* where = NULL;
    for (u64 i = 0; i < relrSize / 8; i++) {
        const u64 e = relr[i];
        if (!(e & 1)) { where = (u64*)(copy + e); *where++ -= base; continue; }
        for (int b = 0; b < 63; b++) if (e >> (b + 1) & 1) where[b] -= base;
        where += 63;
    }
    return true;
}

void __wrap___libnx_init(void* ctx, Handle main_thread, void* saved_lr) {
    if (s_state != STAY_NOT_TRIED) { __real___libnx_init(ctx, main_thread, saved_lr); return; } /* this is the copy */
    const u64 t0 = armGetSystemTick();
    const u64 base = (u64)_start, total = PAGE_UP((u64)__bss_end__ - base);
    const u64 text = (u64)__rodata_start - base, ro = (u64)__relro_start - base, stored = (u64)__bss_start__ - base;
    const Handle self0 = CUR_PROCESS_HANDLE;
    Handle self = self0;
    Entry* heap = NULL; int n = 0;
    u64 seed = t0 ^ 0x9E3779B97F4A7C15ull;
    if (ctx) {
        for (const Entry* e = (const Entry*)ctx;; e++) {
            if (n == 40) { s_state = STAY_NO_CONFIG; break; }
            s_conf[n] = *e;
            if (e->key == EntryType_OverrideHeap) heap = &s_conf[n];
            if (e->key == EntryType_ProcessHandle) self = (Handle)e->value[0];
            if (e->key == EntryType_RandomSeed) seed ^= e->value[0];
            n++;
            if (e->key == EntryType_EndOfList) break;
        }
    } else { /* started without a loader (Ryujinx): give the copy the configuration a loader would */
        u64 all = 0, used = 0, size; void* at = NULL;
        svcGetInfo(&all, InfoType_TotalMemorySize, CUR_PROCESS_HANDLE, 0);
        svcGetInfo(&used, InfoType_UsedMemorySize, CUR_PROCESS_HANDLE, 0);
        size = all > used + BLOCK ? (all - used - BLOCK) & ~(BLOCK - 1) : 0;
        if (size && R_SUCCEEDED(svcSetHeapSize(&at, size))) {
            s_conf[0] = (Entry){EntryType_MainThreadHandle, 0, {main_thread, 0}};
            s_conf[1] = (Entry){EntryType_OverrideHeap, 0, {(u64)at, size}};
            s_conf[2] = (Entry){EntryType_SyscallAvailableHint, 0, {~0ull, ~0ull}};
            s_conf[3] = (Entry){EntryType_SyscallAvailableHint2, 0, {~0ull, 0}};
            s_conf[4] = (Entry){EntryType_ProcessHandle, 0, {CUR_PROCESS_HANDLE, 0}};
            s_conf[5] = (Entry){EntryType_EndOfList, 0, {0, 0}};
            heap = &s_conf[1];
        }
    }
    u64 dst = 0; char* copy = NULL;
    if (s_state == STAY_NO_CONFIG) goto stay;
    if (!heap || heap->value[1] < (512ull << 20) + total) { s_state = STAY_NO_HEAP; goto stay; }
    copy = (char*)((heap->value[0] + heap->value[1] - total) & ~(BLOCK - 1));
    memcpy(copy, (const void*)base, stored);
    if (!plainPointers(copy, base)) { s_state = STAY_RELOCS; goto stay; }
    *(u32*)(copy + ((u64)&s_state - base)) = MOVED;
    armDCacheFlush(copy, text);
    for (int attempt = 0; attempt < 8 && !dst; attempt++) {
        const u64 a = findAddress(total, &seed);
        if (!a) { s_state = STAY_NO_ADDRESS; goto stay; }
        s_rc = svcMapProcessCodeMemory(self, a, (u64)copy, total);
        if (R_SUCCEEDED(s_rc)) dst = a;
    }
    if (!dst) { s_state = STAY_MAP; goto stay; }
    s_rc = svcSetProcessMemoryPermission(self, dst, text, Perm_Rx);
    if (R_SUCCEEDED(s_rc)) s_rc = svcSetProcessMemoryPermission(self, dst + text, ro - text, Perm_R);
    if (R_SUCCEEDED(s_rc)) s_rc = svcSetProcessMemoryPermission(self, dst + ro, total - ro, Perm_Rw);
    if (R_FAILED(s_rc)) {
        /* nothing has run there yet, so the three parts can go back as they came */
        svcUnmapProcessCodeMemory(self, dst, (u64)copy, text);
        svcUnmapProcessCodeMemory(self, dst + text, (u64)copy + text, ro - text);
        svcUnmapProcessCodeMemory(self, dst + ro, (u64)copy + ro, total - ro);
        s_state = STAY_PERM; goto stay;
    }
    armICacheInvalidate((void*)dst, text);
    heap->value[1] = (u64)copy - heap->value[0]; /* the copy's heap ends where its own memory starts */
    *(u64*)(dst + ((u64)&s_ticks - base)) = armGetSystemTick() - t0;
    g_rlPagesEntry = dst;
    __asm__ volatile("dsb ish" ::: "memory");
    const Result out = rl_pages_call(dst, s_conf, ~0ull);
    /* back from a relaunch: every thread of the copy has ended (kartpad_end_threads) */
    g_rlPagesEntry = 0;
    Result rc = svcUnmapProcessCodeMemory(self, dst, (u64)copy, text);
    if (R_SUCCEEDED(rc)) rc = svcUnmapProcessCodeMemory(self, dst + text, (u64)copy + text, ro - text);
    if (R_SUCCEEDED(rc)) rc = svcUnmapProcessCodeMemory(self, dst + ro, (u64)copy + ro, total - ro);
    if (R_FAILED(rc) || !ctx) svcExitProcess(); /* hbloader could not use its heap: end instead of failing in its hands */
    __nx_exit(out, (LoaderReturnFn)saved_lr);
stay:
    __real___libnx_init(ctx, main_thread, saved_lr);
}

// one log line: where the program runs from
void rlnx_pages_status(char* out, unsigned size) {
    static const char* const why[] = {"not tried", "", "too many loader entries", "no heap to use", "unknown relocations",
                                      "no free address", "mapping refused", "permission refused"};
    if (s_state == MOVED)
        snprintf(out, size, "program on 2 MiB blocks at %lx, %lu KiB, moved in %.1f ms", (unsigned long)_start,
                 (unsigned long)((__bss_end__ - _start) >> 10), s_ticks / 19200.0);
    else
        snprintf(out, size, "program on 4 KiB pages at %lx: %s, rc 0x%x", (unsigned long)_start, why[s_state], s_rc);
}
