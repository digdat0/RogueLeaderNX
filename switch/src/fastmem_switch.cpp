// RL-NX (Stage 11, reworked Stage 14 2026-11-28): FASTMEM's address window (-DRL_NX_FASTMEM builds only;
// src/runtime/memory_switch.cpp memInit, src/runtime/vm.cpp).
//
// A 4 GiB range of address space is reserved (libnx virtmem: nothing else is placed there) and guest memory is
// mapped into it at its guest address, so a recompiled F access (ctx.h rd32F...) is window + guest address:
//   window + 0x80000000  the guest RAM arena (with its slack): svcMapProcessCodeMemory of a heap block, then
//                        svcSetProcessMemoryPermission RW (the kernel makes it AliasCodeData, which may be aliased)
//   window + 0xC0000000  the uncached view: a second mapping of the arena's first 128 MiB (svcMapProcessMemory)
//   window + 0xE0000000  the locked cache, mapped like the arena
//   window + 0x7E000000  the VM region: each 4 KiB page the game's page table maps is aliased onto its frame in the
//                        arena (rlnx_fm_vm_map, from vm.cpp's soft-TLB fill) and unmapped again at tlbie / a TLB
//                        flush, so a VM access reads and writes the frame itself, as the hardware MMU does.
// Every other page of the window is unmapped: an F access to IO, the gather pipe or a VM page not mapped yet faults,
// and fastmem_entry.S hands it to rl_fm_slow (memory_switch.cpp), which runs it through rdSlow/wrSlow (a VM miss
// then maps the page, so each page faults once per mapping).
// Stage 11 mapped through a code memory object with MapOwner + RW; Horizon only allows R or RX for MapOwner, so that
// build could not have mapped on a console (Ryujinx accepted it).
// RL-NX (Stage 16d): the reservation is 8 GiB. The first 4 GiB is the read window above; the second (window + 4 GiB,
// ctx.h's F stores) is the store window: the same arena, locked cache and uncached view (svcMapProcessMemory aliases
// of the arena), and only the VM pages the game maps writable. A read-only VM page is aliased in the read window only
// (FM RO ALIAS), so an F store to it still faults into wrSlow and reaches the game's protection fault, which its pager
// needs (Ryujinx probe 21:55: with read-only pages writable in one window the game hit exception 4 with no context).
// g_rlFmMap has one byte per 4 KiB page of the window (bit 0 = read window, bit 1 = store window; Stage 16d); the RL_NX_FASTMEM_PROBE build's F forms test it
// instead of faulting, which is how Ryujinx (no guest fault delivery) runs a fastmem gen.
// The mappings lock heap pages, so a relaunch through hbloader must undo them first (rlnx_fastmem_teardown, from
// clang_tls_switch.c's kartpad_exit_to_loader); a plain exit ends the process and the kernel frees everything.
#include <switch.h>

#include <cstdio>
#include <cstdlib>
#include <cstring>

extern "C" {
unsigned long long g_rlFmBase = 0;  // the window (fastmem_entry.S reads it), 0 until mapped
void rlnx_vm_ro_changed(unsigned idx, long long frame, double ms);  // RL-NX (Stage182): vm.cpp
__attribute__((visibility("hidden"))) unsigned char g_rlFmMap[1u << 20];  // RL-NX (Stage 14): 1 per mapped window page
}

namespace {
constexpr unsigned long long kWindow = 1ull << 32;
constexpr unsigned long long kBlock = 0x200000ull;  // RL-NX (Stage174): the kernel's large page
constexpr unsigned long long kStoreWin = 1ull << 32;  // RL-NX (Stage 16d): the store window, after the read window
constexpr unsigned long long kVmBase = 0x7E000000ull, kVmPages = 0x02000000ull >> 12;
constexpr unsigned long long kUncached = 0xC0000000ull, kUncachedLen = 0x08000000ull;  // up to the IO window
struct Piece {
    void* src = nullptr;
    void* dst = nullptr;
    size_t size = 0;
};
Piece s_ram, s_lc;
void* s_uncached = nullptr;
size_t s_uncachedLen = 0;
void* s_wRam = nullptr;  // RL-NX (Stage 16d): the store window's aliases of the arena, the locked cache and the uncached view
void* s_wLc = nullptr;
void* s_wUncached = nullptr;
unsigned char s_vmW[kVmPages];  // RL-NX (Stage 16d): 1 = the VM page is aliased in the store window too
void* s_vm[kVmPages];  // RL-NX (Stage 14): the arena page each aliased VM page shows (null = not mapped)
unsigned s_vmMapped = 0, s_vmMaps = 0, s_vmUnmaps = 0;
Result s_vmErr = 0;
// RL-NX (Stage 16c): read-only VM pages aliased under FM RO ALIAS. The alias is writable (see vm.cpp), so each one's
// checksum is taken when it is mapped and checked when it is unmapped: a change means an F store (or the game's pager
// rewriting the frame before its tlbie) wrote a page the game had mapped read-only.
unsigned char s_vmRo[kVmPages];
unsigned long long s_vmRoSum[kVmPages];
unsigned s_vmRoMapped = 0, s_vmRoChanged = 0, s_vmRoFirst = ~0u;
u64 s_vmRoTick[kVmPages];  // RL-NX (Stage182): when the read-only alias was made
unsigned long long pageSum(const void* p) {
    const unsigned long long* w = static_cast<const unsigned long long*>(p);
    unsigned long long a = 0x9E3779B97F4A7C15ull, b = 0;
    for (unsigned i = 0; i < 0x1000 / 8; i += 2) {
        a = (a ^ w[i]) * 0x100000001B3ull;
        b = (b + w[i + 1]) ^ (b >> 29);
    }
    return a ^ (b * 0xBF58476D1CE4E5B9ull);
}
// an aliased read-only page is leaving (unmap or a switch to writable): compare it with its checksum
void roCheck(unsigned idx) {
    if (!s_vmRo[idx]) return;
    s_vmRo[idx] = 0;
    s_vmRoMapped--;
    if (pageSum(s_vm[idx]) != s_vmRoSum[idx]) {
        if (!s_vmRoChanged) s_vmRoFirst = idx;
        s_vmRoChanged++;
        // RL-NX (Stage182): both sessions with such a page ended in a damaged level file, so say which page and what ran
        if (s_vmRoChanged <= 32)
            rlnx_vm_ro_changed(idx, static_cast<const char*>(s_vm[idx]) - static_cast<const char*>(s_ram.dst),
                               double(armTicksToNs(armGetSystemTick() - s_vmRoTick[idx])) / 1e6);
    }
}
VirtmemReservation* s_resv = nullptr;
char s_err[200] = "";

Handle self() {
    const Handle h = envGetOwnProcessHandle();
    return h != INVALID_HANDLE ? h : CUR_PROCESS_HANDLE;
}
char* win() { return reinterpret_cast<char*>(g_rlFmBase); }
void markPages(unsigned long long guest, size_t size, unsigned char v) {
    std::memset(g_rlFmMap + (guest >> 12), v, (size + 0xFFF) >> 12);
}

bool mapPiece(Piece& p, void* dst, size_t size) {
    p.size = (size + 0xFFF) & ~size_t(0xFFF);
    // RL-NX (Stage174): a big piece starts on a 2 MiB boundary, in the heap as in the window, so the kernel can map it with
    // 2 MiB blocks. With 4 KiB alignment every 4 KiB of game memory needed an address translation of its own.
    p.src = aligned_alloc(p.size >= kBlock ? kBlock : 0x1000, p.size);
    if (!p.src) {
        snprintf(s_err, sizeof s_err, "no memory for %zu bytes", p.size);
        return false;
    }
    Result rc = svcMapProcessCodeMemory(self(), reinterpret_cast<u64>(dst), reinterpret_cast<u64>(p.src), p.size);
    if (R_FAILED(rc)) {
        snprintf(s_err, sizeof s_err, "svcMapProcessCodeMemory(%p, %zu bytes) rc 0x%x", dst, p.size, rc);
        free(p.src);
        p.src = nullptr;
        return false;
    }
    rc = svcSetProcessMemoryPermission(self(), reinterpret_cast<u64>(dst), p.size, Perm_Rw);
    if (R_FAILED(rc)) {
        snprintf(s_err, sizeof s_err, "svcSetProcessMemoryPermission(%p RW, %zu bytes) rc 0x%x", dst, p.size, rc);
        svcUnmapProcessCodeMemory(self(), reinterpret_cast<u64>(dst), reinterpret_cast<u64>(p.src), p.size);
        free(p.src);
        p.src = nullptr;
        return false;
    }
    p.dst = dst;
    return true;
}
// RL-NX (Stage174): what the page size is worth on this machine. The same 16 MiB of the arena are read one line per 4 KiB in
// a shuffled order (4,096 lines, so the data itself fits the L2 cache), once through the window and once through a second
// mapping that is one 4 KiB page off and therefore cannot use larger pages. About 5 ms, once, before the game starts.
constexpr unsigned kProbePages = 4096;
double s_nsLarge = 0, s_nsSmall = 0;
double chase(const char* at) {
    unsigned p = 0;
    u64 best = ~0ull;
    for (int round = 0; round < 4; round++) {  // the first round also warms the cache
        const u64 t0 = armGetSystemTick();
        for (unsigned i = 0; i < kProbePages * 2; i++) p = *reinterpret_cast<const volatile unsigned*>(at + p);
        const u64 t = armGetSystemTick() - t0;
        if (round && t < best) best = t;
    }
    return p == ~0u ? 0 : armTicksToNs(best) / double(kProbePages * 2);
}
void measurePages(char* w) {
    constexpr size_t len = size_t(kProbePages) << 12;
    char* const ram = static_cast<char*>(s_ram.dst);
    if (s_ram.size < len) return;
    const auto line = [](unsigned page) { return (page << 12) + ((page * 37u & 63u) << 6); };
    for (unsigned i = 0, page = 0; i < kProbePages; i++) {
        const unsigned next = (page * 1229u + 3307u) & (kProbePages - 1);  // visits every page once
        *reinterpret_cast<unsigned*>(ram + line(page)) = line(next);
        page = next;
    }
    s_nsLarge = chase(ram);
    char* const off = w + 0x10001000ull;  // guest 0x10001000: never mapped by the window
    if (R_FAILED(svcMapProcessMemory(off, self(), reinterpret_cast<u64>(ram), len))) return;
    s_nsSmall = chase(off);
    svcUnmapProcessMemory(off, self(), reinterpret_cast<u64>(ram), len);
}
void unmapPiece(Piece& p) {
    if (p.dst) svcUnmapProcessCodeMemory(self(), reinterpret_cast<u64>(p.dst), reinterpret_cast<u64>(p.src), p.size);
    if (p.src) free(p.src);
    p = Piece{};
}
}  // namespace

// Maps the window. ram/lc get the arena's and the locked cache's new addresses. On failure *why says what went wrong
// (the caller stops: a fastmem gen cannot run without the window).
extern "C" bool rlnx_fastmem_map(unsigned char** ram, size_t ramSize, unsigned char** lc, size_t lcSize, const char** why) {
    virtmemLock();
    void* w = virtmemFindAslr(kWindow + kStoreWin + kBlock, 0x10000);  // RL-NX (Stage 16d): read window + store window
    w = reinterpret_cast<void*>((reinterpret_cast<unsigned long long>(w) + kBlock - 1) & ~(kBlock - 1));  // RL-NX (Stage174): 2 MiB aligned
    if (!w) {
        virtmemUnlock();
        *why = "no free 8 GiB of address space";
        return false;
    }
    s_resv = virtmemAddReservation(w, kWindow + kStoreWin);
    const bool ok = s_resv && mapPiece(s_ram, static_cast<char*>(w) + 0x80000000ull, ramSize) &&
                    mapPiece(s_lc, static_cast<char*>(w) + 0xE0000000ull, lcSize);
    if (!ok) {
        unmapPiece(s_ram);
        if (s_resv) virtmemRemoveReservation(s_resv);
        s_resv = nullptr;
        virtmemUnlock();
        *why = s_err[0] ? s_err : "virtmemAddReservation failed";
        return false;
    }
    // RL-NX (Stage 14): the uncached view (0xC0000000) is the same bytes as the cached one. Optional: without it those
    // accesses fault into wrSlow/rdSlow as in Stage 11.
    const size_t ucLen = s_ram.size < kUncachedLen ? s_ram.size : kUncachedLen;
    const Result urc = svcMapProcessMemory(static_cast<char*>(w) + kUncached, self(), reinterpret_cast<u64>(s_ram.dst), ucLen);
    if (R_SUCCEEDED(urc)) s_uncached = static_cast<char*>(w) + kUncached, s_uncachedLen = ucLen;
    // RL-NX (Stage 16d): the store window. Each piece is optional: one that cannot be mapped leaves its F stores faulting
    // into wrSlow (correct, slow), and the log line says so.
    char* const sw = static_cast<char*>(w) + kWindow;
    unsigned wrc = 0;
    Result rc = svcMapProcessMemory(sw + 0x80000000ull, self(), reinterpret_cast<u64>(s_ram.dst), s_ram.size);
    if (R_SUCCEEDED(rc)) s_wRam = sw + 0x80000000ull; else wrc = rc;
    rc = svcMapProcessMemory(sw + 0xE0000000ull, self(), reinterpret_cast<u64>(s_lc.dst), s_lc.size);
    if (R_SUCCEEDED(rc)) s_wLc = sw + 0xE0000000ull; else wrc = rc;
    if (s_uncached) {
        rc = svcMapProcessMemory(sw + kUncached, self(), reinterpret_cast<u64>(s_ram.dst), s_uncachedLen);
        if (R_SUCCEEDED(rc)) s_wUncached = sw + kUncached; else wrc = rc;
    }
    measurePages(static_cast<char*>(w));  // RL-NX (Stage174): before the arena is cleared
    virtmemUnlock();
    std::memset(s_ram.dst, 0, s_ram.size);
    std::memset(s_lc.dst, 0, s_lc.size);
    *ram = static_cast<unsigned char*>(s_ram.dst);
    *lc = static_cast<unsigned char*>(s_lc.dst);
    g_rlFmBase = reinterpret_cast<unsigned long long>(w);
    std::memset(g_rlFmMap, 0, sizeof g_rlFmMap);
    markPages(0x80000000ull, s_ram.size, s_wRam ? 3 : 1);  // RL-NX (Stage 16d): bit 1 = also in the store window
    markPages(0xE0000000ull, s_lc.size, s_wLc ? 3 : 1);
    if (s_uncached) markPages(kUncached, s_uncachedLen, s_wUncached ? 3 : 1);
    if (!s_uncached) snprintf(s_err, sizeof s_err, "uncached view not mapped (svcMapProcessMemory rc 0x%x)", urc);
    else if (wrc) snprintf(s_err, sizeof s_err, "store window incomplete (svcMapProcessMemory rc 0x%x): those stores fault", wrc);
    *why = s_err;
    return true;
}

// RL-NX (Stage 14): alias VM page idx (guest 0x7E000000 + idx * 4 KiB) onto frame, an arena page in the window.
// Called by vm.cpp when its soft TLB fills a page the game maps writable; a page already showing that frame is left.
// RL-NX (Stage 16c): readOnly = the game maps the page read-only (FM RO ALIAS); it is checksummed (s_vmRoSum).
// RL-NX (Stage 16h): an unmap the kernel refuses leaves the alias showing the old frame, with no fault to say so: log it
extern "C" void pc_log_line(const char* fmt, ...);
unsigned s_unmapFails = 0;
void unmapChecked(char* dst, void* src) {
    const Result rc = svcUnmapProcessMemory(dst, self(), reinterpret_cast<u64>(src), 0x1000);
    if (R_FAILED(rc) && ++s_unmapFails <= 16)
        pc_log_line("[fastmem] svcUnmapProcessMemory(window +%llX) failed rc 0x%x (failure %u): the alias still shows the old frame",
                    static_cast<unsigned long long>(dst - win()), rc, s_unmapFails);
}
// RL-NX (Stage 16h): VM CHECK (vm.cpp) - the frame VM page idx is aliased onto (null = none) and whether it has a store alias
extern "C" void* rlnx_fm_vm_frame(unsigned idx, int* storeAlias) {
    if (!g_rlFmBase || idx >= kVmPages) {
        *storeAlias = 0;
        return nullptr;
    }
    *storeAlias = s_vmW[idx];
    return s_vm[idx];
}
extern "C" void rlnx_fm_vm_map(unsigned idx, void* frame, int readOnly) {
    if (!g_rlFmBase || idx >= kVmPages || s_vmErr) return;
    char* dst = win() + kVmBase + (static_cast<unsigned long long>(idx) << 12);
    if (s_vm[idx] == frame) {
        if (!readOnly && s_vmRo[idx]) {  // RL-NX (Stage 16c/d): same frame, now writable: into the store window too
            roCheck(idx);
            if (R_SUCCEEDED(svcMapProcessMemory(dst + kStoreWin, self(), reinterpret_cast<u64>(frame), 0x1000))) {
                s_vmW[idx] = 1;
                g_rlFmMap[(kVmBase >> 12) + idx] = 3;
            }
        }
        return;
    }
    if (s_vm[idx]) {
        roCheck(idx);  // RL-NX (Stage 16c)
        if (s_vmW[idx]) unmapChecked(dst + kStoreWin, s_vm[idx]);  // RL-NX (Stage 16d; 16h: checked)
        s_vmW[idx] = 0;
        unmapChecked(dst, s_vm[idx]);  // RL-NX (Stage 16h): checked
        s_vm[idx] = nullptr;
        g_rlFmMap[(kVmBase >> 12) + idx] = 0;
        s_vmMapped--;
    }
    const Result rc = svcMapProcessMemory(dst, self(), reinterpret_cast<u64>(frame), 0x1000);
    if (R_FAILED(rc)) {
        s_vmErr = rc;  // stop trying: the VM then runs through the fault path, as Stage 11 did
        return;
    }
    s_vm[idx] = frame;
    g_rlFmMap[(kVmBase >> 12) + idx] = 1;
    s_vmMapped++;
    s_vmMaps++;
    // RL-NX (Stage 16d): a writable page goes into the store window as well (a failure only leaves its stores faulting)
    if (!readOnly && R_SUCCEEDED(svcMapProcessMemory(dst + kStoreWin, self(), reinterpret_cast<u64>(frame), 0x1000))) {
        s_vmW[idx] = 1;
        g_rlFmMap[(kVmBase >> 12) + idx] = 3;
    }
    if (readOnly) {  // RL-NX (Stage 16c)
        s_vmRo[idx] = 1;
        s_vmRoSum[idx] = pageSum(frame);
        s_vmRoTick[idx] = armGetSystemTick();  // RL-NX (Stage182)
        s_vmRoMapped++;
    }
}
extern "C" void rlnx_fm_vm_unmap(unsigned idx) {
    if (!g_rlFmBase || idx >= kVmPages || !s_vm[idx]) return;
    roCheck(idx);  // RL-NX (Stage 16c)
    if (s_vmW[idx])  // RL-NX (Stage 16d): the store window's alias first (16h: checked)
        unmapChecked(win() + kStoreWin + kVmBase + (static_cast<unsigned long long>(idx) << 12), s_vm[idx]);
    s_vmW[idx] = 0;
    unmapChecked(win() + kVmBase + (static_cast<unsigned long long>(idx) << 12), s_vm[idx]);  // RL-NX (Stage 16h): checked
    s_vm[idx] = nullptr;
    g_rlFmMap[(kVmBase >> 12) + idx] = 0;
    s_vmMapped--;
    s_vmUnmaps++;
}
extern "C" void rlnx_fm_vm_unmap_all(void) {
    if (!s_vmMapped) return;
    for (unsigned i = 0; i < kVmPages && s_vmMapped; i++) rlnx_fm_vm_unmap(i);
}
// "[fastmem]" status: aliased VM pages now, maps and unmaps so far, the first map error (0 = none)
extern "C" void rlnx_fm_vm_stats(unsigned* mapped, unsigned* maps, unsigned* unmaps, unsigned* err) {
    *mapped = s_vmMapped;
    *maps = s_vmMaps;
    *unmaps = s_vmUnmaps;
    *err = s_vmErr;
}
// RL-NX (Stage 16c): read-only pages aliased now, how many changed while aliased, and the first one (VM page index)
extern "C" void rlnx_fm_vm_ro_stats(unsigned* mapped, unsigned* changed, unsigned* first) {
    *mapped = s_vmRoMapped;
    *changed = s_vmRoChanged;
    *first = s_vmRoFirst;
}

// Stage143. Only on resource failure, before any stale alias is dropped.
extern "C" unsigned rlnx_fm_vm_ro_pending(unsigned* first) {
    unsigned count=0;
    for (unsigned i=0;i<kVmPages;++i)
        if (s_vmRo[i] && s_vm[i] && pageSum(s_vm[i])!=s_vmRoSum[i]) {
            if (!count) *first=i;
            ++count;
        }
    return count;
}

// RL-NX (Stage174): nanoseconds per read in the measurement above (0 = not measured)
extern "C" void rlnx_fm_page_speed(double* window, double* small) { *window = s_nsLarge; *small = s_nsSmall; }

// Relaunch (kartpad_exit_to_loader): give the heap pages back before hbloader loads the next NRO.
extern "C" void rlnx_fastmem_teardown(void) {
    if (!g_rlFmBase) return;
    rlnx_fm_vm_unmap_all();
    // RL-NX (Stage 16d): the store window's aliases
    if (s_wUncached) svcUnmapProcessMemory(s_wUncached, self(), reinterpret_cast<u64>(s_ram.dst), s_uncachedLen);
    if (s_wLc) svcUnmapProcessMemory(s_wLc, self(), reinterpret_cast<u64>(s_lc.dst), s_lc.size);
    if (s_wRam) svcUnmapProcessMemory(s_wRam, self(), reinterpret_cast<u64>(s_ram.dst), s_ram.size);
    s_wUncached = s_wLc = s_wRam = nullptr;
    if (s_uncached) svcUnmapProcessMemory(s_uncached, self(), reinterpret_cast<u64>(s_ram.dst), s_uncachedLen);
    s_uncached = nullptr;
    g_rlFmBase = 0;
    unmapPiece(s_lc);
    unmapPiece(s_ram);
    virtmemLock();
    if (s_resv) virtmemRemoveReservation(s_resv);
    s_resv = nullptr;
    virtmemUnlock();
}
