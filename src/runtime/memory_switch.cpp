// RL-NX: guest memory on Horizon. Replaces memory.cpp, which assumes mmap/VirtualAlloc, a fixed
// 4 GiB reservation at a chosen address, and a SIGSEGV/VEH handler that commits pages on first
// touch. A Horizon app has none of those, so:
//
//   * guest RAM is one 256 MiB arena allocated at start (ctx.h has the mapping: guest 0x80000000 is
//     g_ram[0], the uncached view 0xC0000000 is folded onto it by masking),
//   * the "pages past the end of MEM1 are committed when first touched" trick is unnecessary: the
//     whole window is already readable and zero-filled, which is what hardware does for those reads,
//   * the locked cache (0xE0000000) gets its own 16 KiB buffer,
//   * the guest threads' fiber stacks come from the heap instead of a fixed reservation.
//
// Nothing here faults, so there is no fault dump and no host crash path for guest memory: a guest
// address outside the arena is a plain out-of-bounds read (see memPtr in ctx.h) and shows up as
// corruption rather than a clean report. Keep R2_WATCH available when debugging that.
#include <cstdio>  // RL-NX (Stage 9): the VM census file
#include <cstddef>  // RL-NX (Stage 11): offsetof (FASTMEM)
#include <utility>  // RL-NX (Stage 11): std::swap (FASTMEM)
#include <cstdlib>
#include <cstring>

#include "perfmon.h"  // RL-NX: slow-path access counters (PERF LOG)
#include "runtime.h"
#include "savestate.h"

extern "C" void rl_nx_prof_anchor(void);  // prof_switch.cpp: the address anchor the reports subtract (RL-NX Stage 16f: moved up)
namespace rt {
#if defined(R2_DECOMP)
extern const u8 g_decompData[];  // RL-NX (Stage185)
extern const u32 g_decompDataSize, g_decompFunctions;
#endif
bool stallTraceOn(); // RL-NX: existing watchdog getter.

// RL-NX (9.38): hidden so the guest accessors reach it with adrp + ldr instead of a GOT load (see ctx.h).
u8* g_ram __attribute__((visibility("hidden"))) = nullptr;
static u8* s_stacks = nullptr;
// RL-NX (9.53): global and hidden (was a file static) so ctx.h's inline second tier reaches the locked cache
// without a call; s_lockedCache stays as the old name for the code below.
u8* g_lockedCache RT_HIDDEN = nullptr;
#define s_lockedCache g_lockedCache

u8* lockedCachePtr() { return s_lockedCache; }

// RL-NX (9.37): the out-of-line half of the guest accessors (ctx.h: inArena). Each is the chain the inline
// accessors used to carry, in the same order and with the same meanings: IO registers first (0xC8000000
// masks into the arena the way the uncached view does, so it has to be recognised before the mask), then
// the VM region - split byte by byte when the access crosses a 4 KiB page, which is why vmr/vmw cannot be
// used blind there - then the locked cache, then plain arena RAM. Nothing about the results changed; only
// where the code lives, so the fast path is one compare instead of four.
namespace {

// One access of n bytes from a host pointer, big-endian like the guest.
inline u32 rdBytes(const u8* p, int n) {
    if (n == 1) return *p;
    if (n == 2) {
        u16 v;
        memcpy(&v, p, 2);
        return __builtin_bswap16(v);
    }
    u32 v;
    memcpy(&v, p, 4);
    return __builtin_bswap32(v);
}

inline void wrBytes(u8* p, u32 v, int n) {
    if (n == 1) {
        *p = u8(v);
    } else if (n == 2) {
        const u16 s = __builtin_bswap16(u16(v));
        memcpy(p, &s, 2);
    } else {
        const u32 s = __builtin_bswap32(v);
        memcpy(p, &s, 4);
    }
}

}  // namespace

// RL-NX: each branch counts its access in rl_pm (perfmon.h) - one add, no clock read - so the PERF LOG
// line shows how many guest accesses miss the inline arena path, and where they go.
// RL-NX (9.53): split in two. rdSlow/wrSlow (preserve_most, see ctx.h) answer the common cases with no further
// call - a VM access whose page is in the TLB and stays in it, the locked cache, a gather-pipe append - and
// everything else goes to the old chain below, unchanged (IO first). The VM test comes before IO here safely:
// 0x7E000000-0x7FFFFFFF and the IO window do not overlap. Each access is still counted exactly once.
// RL-NX (Stage 16f): a guest access that is not IO, VM, the locked cache, the uncached view or the 256 MiB arena (hardware
// log 0919: a read of 95866BD3 right after picking a ship). memPtr folds it to g_ram + 0x15866BD3, past the arena: a plain build
// read host memory beyond it, and a FASTMEM build faulted there again, re-entered rdSlow for the same address and looped until
// the stack ran out (2168-0002 in __libnx_exception_entry, rdSlow/rl_fm_slow repeating in the trace). Such an access now reads 0
// and drops the write, as unmapped physical memory does on the console, and is logged with the last faulting F site.
namespace {
uintptr_t s_fmLastPc = 0;  // RL-NX (Stage 16f): fmCount sets it (FASTMEM builds): the host pc of the F access being run
u64 s_wildCount = 0;
[[gnu::noinline]] void wildAccess(u32 a, int n, bool write, u32 v) {
    const u64 k = ++s_wildCount;
    // RL-NX: Bound runaway logging to powers of two, keeping the first invalid store.
    static bool firstWrite=false;
    const bool newWrite=write && !firstWrite;
    if (write) firstWrite=true;
    if (!newWrite && k > 16 && (k & (k-1))) return;
    // RL-NX: A probe access has no hardware fault PC; the guest chain still names its owner.
    if ((k <= 2 || newWrite) && stallTraceOn()) {
        const auto chain=guestBacktrace();
        if (!chain.empty()) {
            const Ctx& c=curCtx();
            logf("mem", "wild owner: fn=%08X lr=%08X sp=%08X r3=%08X r4=%08X r5=%08X; %s",
                 c.curFn,c.lr,c.r[1],c.r[3],c.r[4],c.r[5],chain.c_str());
        }
    }
    const uintptr_t anchor = reinterpret_cast<uintptr_t>(&rl_nx_prof_anchor);
    if (write)
        logf("mem", "wild guest write of %08X (%d bytes, value %08X) dropped; last F fault site anchor%+lld (%llu so far)", a, n, v,
             (long long)(s_fmLastPc - anchor), (unsigned long long)k);
    else
        logf("mem", "wild guest read of %08X (%d bytes) answered 0; last F fault site anchor%+lld (%llu so far)", a, n,
             (long long)(s_fmLastPc - anchor), (unsigned long long)k);
}
inline bool inArenaFold(u32 a, int n) { return ((a - kGuestRamBase) & kGuestRamMask) <= kGuestRamSize - u32(n); }

[[gnu::noinline]] u32 rdChain(u32 a, int n) {
    if (isIo(a)) {
        rl_pm.ioRd[rlPmIoBlock(a)]++;
        return ioRead(a, n);
    }
    if (isVm(a)) {
        rl_pm.vmRd++;
        return crossesPage(a, n) ? rdSplit(a, n) : rdBytes(vmr(a), n);
    }
    if (a - kLockedCacheBase < kLockedCacheLen) {
        rl_pm.lcRd++;
        return rdBytes(s_lockedCache + (a & (kLockedCacheLen - 1)), n);
    }
    rl_pm.otherRd++;
    if (!inArenaFold(a, n)) [[unlikely]] {  // RL-NX (Stage 16f)
        wildAccess(a, n, false, 0);
        return 0;
    }
    return rdBytes(memPtr(a), n);
}

[[gnu::noinline]] void wrChain(u32 a, u32 v, int n) {
    // The masks match the ioWrite arguments the inline accessors passed (a byte write must not reach
    // the 16/32-bit register paths with the upper bits of the guest's register set).
    if (isIo(a)) {
        rl_pm.ioWr[rlPmIoBlock(a)]++;  // RL-NX: PERF LOG counters (see rdSlow)
        return ioWrite(a, n == 1 ? (v & 0xFF) : n == 2 ? (v & 0xFFFF) : v, n);
    }
    if (isVm(a)) {
        rl_pm.vmWr++;
        if (crossesPage(a, n)) return wrSplit(a, v, n);
        return wrBytes(vmw(a), v, n);
    }
    if (a - kLockedCacheBase < kLockedCacheLen) {
        rl_pm.lcWr++;
        return wrBytes(s_lockedCache + (a & (kLockedCacheLen - 1)), v, n);
    }
    rl_pm.otherWr++;
    if (!inArenaFold(a, n)) [[unlikely]] return wildAccess(a, n, true, v);  // RL-NX (Stage 16f)
    wrBytes(memPtr(a), v, n);
}
}  // namespace

// RL-NX (Stage 9): the VM census (- menu VM CENSUS, default off). Each VM access that reaches rdSlow/wrSlow
// records its caller (the return address: a load or store site in the recompiled code) in a small hash table, and
// every 30 s vmCensusFrame writes the table to logs/vmcensus.txt with the runtime address of rl_nx_prof_anchor, so
// switch/tools/vm_census.py can map each site to its gen/code_NNN.cpp line and from there to the guest pc (the
// "// PC: WORD" comment above it). That list (config/GSWE64/vmsites.txt) tells r2recomp which accesses get the
// inline VM TLB form. Off, the cost is one load and a not-taken branch on the VM path; on, writing the file stalls
// the game thread for a moment every 30 s (a diagnostic mode, not for play).
bool g_vmCensus RT_HIDDEN = false;
// RL-NX (Stage 40): SLOW LEAF (- menu, R2_SLOW_LEAF, default off). g_slowLeaf is what rdSlow/wrSlow test: the row,
// and VM CENSUS off (the census records callers in the full routines).
bool g_slowLeaf RT_HIDDEN = false;
static bool s_slowLeafWant = false;
namespace {
// RL-NX (Stage 11): + ord/owr, the site's other slow accesses (uncached view, IO, the gather pipe through a plain store,
// anything not VM or the locked cache): the sites a fastmem build must keep tested. vm_census.py reads the first three columns only.
struct CensusSlot {
    uintptr_t ra;
    u32 rd, wr, ord, owr;
};
constexpr u32 kCensusSlots = 1u << 15;
CensusSlot* s_census = nullptr;
u32 s_censusUsed = 0, s_censusLost = 0;
[[gnu::noinline]] void censusHit(uintptr_t ra, bool write, bool vm = true) {  // RL-NX (Stage 11): vm
    if (!s_census) return;
    u32 h = u32((ra >> 2) * 0x9E3779B1u) & (kCensusSlots - 1);
    for (u32 probe = 0; probe < 32; probe++, h = (h + 1) & (kCensusSlots - 1)) {
        CensusSlot& e = s_census[h];
        if (e.ra == ra || e.ra == 0) {
            if (e.ra == 0) {
                if (s_censusUsed >= kCensusSlots * 3 / 4) break;
                e.ra = ra;
                s_censusUsed++;
            }
            if (vm) (write ? e.wr : e.rd)++;
            else (write ? e.owr : e.ord)++;  // RL-NX (Stage 11)
            return;
        }
    }
    s_censusLost++;
}
}  // namespace
#define RT_CENSUS(w)                                                                     \
    do {                                                                                 \
        if (g_vmCensus) [[unlikely]]                                                     \
            censusHit(reinterpret_cast<uintptr_t>(__builtin_return_address(0)), (w));    \
    } while (0)
// RL-NX (Stage 11): a slow access that is not a VM TLB hit (counted as VM when the address is in the VM window)
#define RT_CENSUS_ANY(w, a)                                                                              \
    do {                                                                                                 \
        if (g_vmCensus) [[unlikely]]                                                                     \
            censusHit(reinterpret_cast<uintptr_t>(__builtin_return_address(0)), (w), (a) - kVmStart < kVmLen); \
    } while (0)

void vmCensusSet(bool on) {
    if (on && !s_census) s_census = static_cast<CensusSlot*>(calloc(kCensusSlots, sizeof(CensusSlot)));
    g_vmCensus = on && s_census;
    g_slowLeaf = s_slowLeafWant && !g_vmCensus;  // RL-NX (Stage 40)
    logf("census", "VM CENSUS %s (logs/vmcensus.txt every 30 s; switch/tools/vm_census.py reads it)", g_vmCensus ? "on" : "off");
}
bool vmCensusOn() { return g_vmCensus; }


// --- RL-NX (Stage 11): FASTMEM (-DRL_NX_FASTMEM; switch/src/fastmem_switch.cpp maps the window, fastmem_entry.S
// catches the faults). rl_fm_slow runs one faulting F access, in ordinary context on the faulting thread: decode
// it (the data abort's syndrome when it is valid - single GPR loads and stores - else the instruction: FP/SIMD
// single loads and stores, and pairs with a plain offset), run it through rdSlow/wrSlow as the tested forms would,
// write a load's value into the record and step its pc past the instruction. Each faulting pc is counted;
// fmFrame logs the busiest every 30 s and writes logs/fmcensus.txt in the census format, so
// switch/tools/vm_census.py --fastmem can turn it into config/GSWE64/fmchecked.txt (those sites then stay tested).
#if defined(RL_NX_FASTMEM)
}  // namespace rt
extern "C" unsigned long long g_rlFmBase;  // fastmem_switch.cpp
extern "C" void rlnx_pages_status(char* out, unsigned size);        // RL-NX (Stage174): pages_switch.c
extern "C" void rlnx_fm_page_speed(double* window, double* small);  // RL-NX (Stage174): fastmem_switch.cpp
extern "C" bool rlnx_fastmem_map(unsigned char** ram, size_t ramSize, unsigned char** lc, size_t lcSize, const char** why);
extern "C" void rlnx_fm_vm_stats(unsigned* mapped, unsigned* maps, unsigned* unmaps, unsigned* err);  // RL-NX (Stage 14)
extern "C" void rlnx_fm_vm_ro_stats(unsigned* mapped, unsigned* changed, unsigned* first);  // RL-NX (Stage 16c)
namespace rt {
namespace {
struct FmRec {
    u64 x[31];
    u64 sp, pc, pstate, far, esr;
    u8 q[32][16];
    u64 fpsr, fpcr;
    u8 seen[32][16];  // RL-NX (Stage168): q0-q31 as the trampoline found them; q is what the exception saved
};
static_assert(offsetof(FmRec, sp) == 0xF8 && offsetof(FmRec, pc) == 0x100 && offsetof(FmRec, esr) == 0x118 &&
                  offsetof(FmRec, q) == 0x120 && offsetof(FmRec, fpsr) == 0x320 &&
                  offsetof(FmRec, seen) == 0x330 && sizeof(FmRec) <= 0x540,
              "fastmem_entry.S has these offsets");
struct FmSite {
    uintptr_t pc;
    u32 rd, wr;
};
constexpr u32 kFmSites = 4096;
FmSite s_fmSite[kFmSites];
u32 s_fmUsed = 0, s_fmLost = 0;
u64 s_fmFaults = 0, s_fmBad = 0;
u64 s_fmVecBad = 0;  // RL-NX (Stage168): faults whose trampoline saw other vector registers than the exception did
bool s_fmSelfTesting = false;  // RL-NX (Stage 16b): fmSelfTest is running - an undecoded form is skipped, not reported
void fmCount(uintptr_t pc, bool write) {
    s_fmFaults++;
    s_fmLastPc = pc;  // RL-NX (Stage 16f): named by a wild access (rdChain/wrChain)
    u32 h = u32((pc >> 2) * 0x9E3779B1u) & (kFmSites - 1);
    for (u32 probe = 0; probe < 32; probe++, h = (h + 1) & (kFmSites - 1)) {
        FmSite& e = s_fmSite[h];
        if (e.pc != pc && e.pc != 0) continue;
        if (!e.pc) {
            if (s_fmUsed >= kFmSites * 3 / 4) break;
            e.pc = pc;
            s_fmUsed++;
        }
        (write ? e.wr : e.rd)++;
        return;
    }
    s_fmLost++;
}
u64 fmLoadRaw(u32 ga, u32 n) {
    switch (n) {
    case 1: return rdSlow(ga, 1);
    case 2: return __builtin_bswap16(u16(rdSlow(ga, 2)));
    case 4: return __builtin_bswap32(rdSlow(ga, 4));
    default: return __builtin_bswap64((u64(rdSlow(ga, 4)) << 32) | rdSlow(ga + 4, 4));
    }
}
void fmStoreRaw(u32 ga, u64 raw, u32 n) {
    switch (n) {
    case 1: wrSlow(ga, u32(raw & 0xFF), 1); break;
    case 2: wrSlow(ga, __builtin_bswap16(u16(raw)), 2); break;
    case 4: wrSlow(ga, __builtin_bswap32(u32(raw)), 4); break;
    default: {
        const u64 v = __builtin_bswap64(raw);
        wrSlow(ga, u32(v >> 32), 4);
        wrSlow(ga + 4, u32(v), 4);
    }
    }
}
// one element: n bytes at guest address ga into or out of register rt (fp: the vector register file)
void fmElement(FmRec* r, u32 ga, u32 n, u32 rt, bool fp, bool load, bool sext, bool sf) {
    if (fp) {
        if (load) {
            u8 b[16] = {};
            const u64 lo = fmLoadRaw(ga, n > 8 ? 8 : n);
            memcpy(b, &lo, n > 8 ? 8 : n);
            if (n > 8) {
                const u64 hi = fmLoadRaw(ga + 8, 8);
                memcpy(b + 8, &hi, 8);
            }
            memcpy(r->q[rt], b, 16);  // a scalar load clears the rest of the register
        } else {
            u64 lo = 0, hi = 0;
            memcpy(&lo, r->q[rt], n > 8 ? 8 : n);
            fmStoreRaw(ga, lo, n > 8 ? 8 : n);
            if (n > 8) {
                memcpy(&hi, r->q[rt] + 8, 8);
                fmStoreRaw(ga + 8, hi, 8);
            }
        }
        return;
    }
    if (load) {
        u64 v = fmLoadRaw(ga, n);
        if (sext && n < 8) {
            const u32 sh = 64 - 8 * n;
            v = u64(s64(v << sh) >> sh);
        }
        if (!sf) v = u32(v);
        if (rt != 31) r->x[rt] = v;
    } else {
        fmStoreRaw(ga, rt == 31 ? 0 : r->x[rt], n);
    }
}
}  // namespace
}  // namespace rt
namespace rt {
// RL-NX (Stage168): the vector check's totals. Printed every 30 s when something was lost, and before the fatal line
// of an indirect call out of memory (the level-start crash), with the last faulting pc.
void fmVecStatus(bool always) {
    if (!always && !s_fmVecBad) return;
    logf("fastmem", "vector check: %llu faults, %llu lost and repaired; last fault at %llx, anchor %llx",
         (unsigned long long)s_fmFaults, (unsigned long long)s_fmVecBad,
         (unsigned long long)s_fmLastPc, (unsigned long long)reinterpret_cast<uintptr_t>(&rl_nx_prof_anchor));
}
}  // namespace rt
extern "C" int rl_fm_slow(rt::FmRec* r) {
    using namespace rt;
    // RL-NX (Stage168): r->q was saved inside the exception and is what the thread gets back; say so if the return
    // into the trampoline changed a register.
    if (memcmp(r->seen, r->q, sizeof r->q) != 0) [[unlikely]] {
        if (++s_fmVecBad <= 8)
            for (u32 i = 0; i < 32; i++)
                if (memcmp(r->seen[i], r->q[i], 16) != 0) {
                    u64 a[2], b[2];
                    memcpy(a, r->q[i], 16);
                    memcpy(b, r->seen[i], 16);
                    logf("fastmem", "VECTOR LOST at pc %llx: q%u was %016llx%016llx, trampoline saw %016llx%016llx (repaired)",
                         (unsigned long long)r->pc, i, (unsigned long long)a[1], (unsigned long long)a[0],
                         (unsigned long long)b[1], (unsigned long long)b[0]);
                }
    }
    const u32 insn = *reinterpret_cast<const u32*>(uintptr_t(r->pc));
    const u64 base = g_rlFmBase;
    const u32 esr = u32(r->esr);
    auto guest = [&](u64 a, u32& ga) {
        if (a - base >= (1ull << 33)) return false;  // RL-NX (Stage 16d): read window + store window; u32 drops the 4 GiB
        ga = u32(a - base);
        return true;
    };
    u32 ga = 0;
    if ((insn & 0x3B800000u) == 0x29000000u) {  // LDP/STP/LDPSW, signed offset (no writeback)
        const u32 opc = insn >> 30, rn = (insn >> 5) & 31, rt = insn & 31, rt2 = (insn >> 10) & 31;
        const bool fp = (insn >> 26) & 1, load = (insn >> 22) & 1;
        u32 n;
        bool sext = false, sf = true;
        if (fp) {
            if (opc == 3) return 0;
            n = 4u << opc;
        } else {
            if (opc == 3 || (opc == 1 && !load)) return 0;
            n = opc == 2 ? 8 : 4;
            sext = opc == 1;
            sf = opc != 0;
        }
        s32 imm = s32((insn >> 15) & 0x7F);
        if (imm & 0x40) imm -= 0x80;
        const u64 a = (rn == 31 ? r->sp : r->x[rn]) + u64(s64(imm) * s64(n));
        if (!guest(a, ga)) return 0;
        fmCount(uintptr_t(r->pc), !load);
        fmElement(r, ga, n, rt, fp, load, sext, sf);
        fmElement(r, ga + n, n, rt2, fp, load, sext, sf);
        r->pc += 4;
        return 1;
    }
    if (!guest(r->far, ga)) return 0;
    if ((esr >> 26) == 0x24 && ((esr >> 24) & 1)) {  // a valid syndrome: a single GPR load or store
        const u32 n = 1u << ((esr >> 22) & 3), rt = (esr >> 16) & 31;
        const bool sext = (esr >> 21) & 1, sf = (esr >> 15) & 1, write = (esr >> 6) & 1;
        fmCount(uintptr_t(r->pc), write);
        fmElement(r, ga, n, rt, false, !write, sext, sf);
        r->pc += 4;
        return 1;
    }
    // load/store register: unsigned offset, unscaled offset, register offset (none writes the base back)
    if ((insn & 0x3B000000u) == 0x39000000u || (insn & 0x3B200C00u) == 0x38000000u || (insn & 0x3B200C00u) == 0x38200800u) {
        const u32 size = insn >> 30, opc = (insn >> 22) & 3, rt = insn & 31;
        const bool fp = (insn >> 26) & 1;
        u32 n;
        bool load, sext = false, sf = true;
        if (fp) {
            n = 1u << (size | ((opc & 2) << 1));
            if (n > 16) return 0;
            load = opc & 1;
        } else {
            n = 1u << size;
            load = opc != 0;
            if (opc >= 2) {
                if (size == 3) return 0;  // prfm / unallocated
                sext = true;
                sf = opc == 2;
            } else sf = size == 3;
        }
        fmCount(uintptr_t(r->pc), !load);
        fmElement(r, ga, n, rt, fp, load, sext, sf);
        r->pc += 4;
        return 1;
    }
    // RL-NX (Stage 16b): the forms the FMDOL gen added. GCC merges F loads into SIMD lanes (ld1 {v.s}[i], 4671
    // sites in build 2105, which crashed at boot in f_8002759C), and writeback forms may address the window too.
    const u32 rn = (insn >> 5) & 31;
    const u64 baseReg = rn == 31 ? r->sp : r->x[rn];
    auto writeBack = [&](u64 v) {
        if (rn == 31) r->sp = v;
        else r->x[rn] = v;
    };
    // LDR/STR (immediate) post-index (bits 11:10 = 01) and pre-index (11): GPR and FP/SIMD
    if ((insn & 0x3B200400u) == 0x38000400u) {
        const u32 size = insn >> 30, opc = (insn >> 22) & 3, rt = insn & 31;
        const bool fp = (insn >> 26) & 1, pre = (insn >> 11) & 1;
        s32 imm = s32((insn >> 12) & 0x1FF);
        if (imm & 0x100) imm -= 0x200;
        u32 n;
        bool load, sext = false, sf = true;
        if (fp) {
            n = 1u << (size | ((opc & 2) << 1));
            if (n > 16) return 0;
            load = opc & 1;
        } else {
            n = 1u << size;
            load = opc != 0;
            if (opc >= 2) {
                if (size == 3) return 0;
                sext = true;
                sf = opc == 2;
            } else sf = size == 3;
        }
        const u64 a = pre ? baseReg + u64(s64(imm)) : baseReg;
        if (!guest(a, ga)) return 0;
        fmCount(uintptr_t(r->pc), !load);
        fmElement(r, ga, n, rt, fp, load, sext, sf);
        writeBack(baseReg + u64(s64(imm)));
        r->pc += 4;
        return 1;
    }
    // LDP/STP post-index (0x28800000) and pre-index (0x29800000)
    if ((insn & 0x3A800000u) == 0x28800000u) {
        const u32 opc = insn >> 30, rt = insn & 31, rt2 = (insn >> 10) & 31;
        const bool fp = (insn >> 26) & 1, load = (insn >> 22) & 1, pre = (insn >> 24) & 1;
        u32 n;
        bool sext = false, sf = true;
        if (fp) {
            if (opc == 3) return 0;
            n = 4u << opc;
        } else {
            if (opc == 3 || (opc == 1 && !load)) return 0;
            n = opc == 2 ? 8 : 4;
            sext = opc == 1;
            sf = opc != 0;
        }
        s32 imm = s32((insn >> 15) & 0x7F);
        if (imm & 0x40) imm -= 0x80;
        const u64 off = u64(s64(imm) * s64(n));
        const u64 a = pre ? baseReg + off : baseReg;
        if (!guest(a, ga)) return 0;
        fmCount(uintptr_t(r->pc), !load);
        fmElement(r, ga, n, rt, fp, load, sext, sf);
        fmElement(r, ga + n, n, rt2, fp, load, sext, sf);
        writeBack(baseReg + off);
        r->pc += 4;
        return 1;
    }
    // AdvSIMD load/store single structure (LD1-4/ST1-4 lane, LD1R-LD4R), no offset or post-index
    if ((insn & 0xBF000000u) == 0x0D000000u) {
        const bool q = (insn >> 30) & 1, load = (insn >> 22) & 1, post = (insn >> 23) & 1;
        const u32 opcode = (insn >> 13) & 7, s = (insn >> 12) & 1, size = (insn >> 10) & 3, rt = insn & 31;
        const u32 rm = (insn >> 16) & 31;
        if (!post && rm != 0) return 0;
        const u32 selem = ((opcode & 1) << 1 | ((insn >> 21) & 1)) + 1;
        u32 n, idx = 0;
        bool repl = false;
        switch (opcode >> 1) {
        case 0: n = 1; idx = (u32(q) << 3) | (s << 2) | size; break;
        case 1:
            if (size & 1) return 0;
            n = 2; idx = (u32(q) << 2) | (s << 1) | (size >> 1);
            break;
        case 2:
            if (size == 0) { n = 4; idx = (u32(q) << 1) | s; }
            else if (size == 1 && !s) { n = 8; idx = q; }
            else return 0;
            break;
        default:
            if (!load || s) return 0;
            n = 1u << size;
            repl = true;
            break;
        }
        if (!guest(baseReg, ga)) return 0;
        fmCount(uintptr_t(r->pc), !load);
        for (u32 e = 0; e < selem; e++) {
            u8* reg = r->q[(rt + e) & 31];
            const u32 ea = ga + e * n;
            if (repl) {
                const u64 raw = fmLoadRaw(ea, n);
                const u32 bytes = q ? 16 : 8;
                u8 b[16] = {};
                for (u32 o = 0; o < bytes; o += n) memcpy(b + o, &raw, n);
                memcpy(reg, b, 16);  // the 64-bit form clears the upper half
            } else if (load) {
                const u64 raw = fmLoadRaw(ea, n);
                memcpy(reg + idx * n, &raw, n);  // a lane load keeps the other lanes
            } else {
                u64 raw = 0;
                memcpy(&raw, reg + idx * n, n);
                fmStoreRaw(ea, raw, n);
            }
        }
        if (post) writeBack(baseReg + (rm == 31 ? u64(selem * n) : r->x[rm]));
        r->pc += 4;
        return 1;
    }
    // AdvSIMD load/store multiple structures (LD1-4/ST1-4 whole registers), no offset or post-index
    if ((insn & 0xBF200000u) == 0x0C000000u && (((insn >> 23) & 1) || ((insn >> 16) & 31) == 0)) {
        const bool q = (insn >> 30) & 1, load = (insn >> 22) & 1, post = (insn >> 23) & 1;
        const u32 opcode = (insn >> 12) & 15, size = (insn >> 10) & 3, rt = insn & 31, rm = (insn >> 16) & 31;
        u32 rpt, selem;
        switch (opcode) {
        case 0: rpt = 1; selem = 4; break;
        case 2: rpt = 4; selem = 1; break;
        case 4: rpt = 1; selem = 3; break;
        case 6: rpt = 3; selem = 1; break;
        case 7: rpt = 1; selem = 1; break;
        case 8: rpt = 1; selem = 2; break;
        case 10: rpt = 2; selem = 1; break;
        default: return 0;
        }
        if (size == 3 && !q && selem > 1) return 0;
        const u32 esz = 1u << size, elems = (q ? 16 : 8) / esz;
        if (!guest(baseReg, ga)) return 0;
        fmCount(uintptr_t(r->pc), !load);
        u32 ea = ga;
        for (u32 rp = 0; rp < rpt; rp++)
            for (u32 e = 0; e < elems; e++)
                for (u32 k = 0; k < selem; k++) {
                    u8* reg = r->q[(rt + rp + k) & 31];
                    if (load) {
                        if (e == 0) memset(reg + (q ? 16 : 8), 0, q ? 0 : 8);  // the 64-bit form clears the upper half
                        const u64 raw = fmLoadRaw(ea, esz);
                        memcpy(reg + e * esz, &raw, esz);
                    } else {
                        u64 raw = 0;
                        memcpy(&raw, reg + e * esz, esz);
                        fmStoreRaw(ea, raw, esz);
                    }
                    ea += esz;
                }
        if (post) writeBack(baseReg + (rm == 31 ? u64(ea - ga) : r->x[rm]));
        r->pc += 4;
        return 1;
    }
    s_fmBad++;
    if (s_fmSelfTesting) {  // RL-NX (Stage 16b): the self-test logs it as failed instead of crashing the boot
        r->pc += 4;
        return 1;
    }
    return 0;
}
namespace rt {
namespace {
// game thread, once per vblank (vmCensusFrame): every 30 s, the faults so far
void fmFrame() {
    static u32 frames = 0;
    static u64 lastFaults = 0;
    if (++frames < 1800) return;
    frames = 0;
    {  // RL-NX (Stage 14): the VM aliases (fastmem_switch.cpp)
        unsigned mapped, maps, unmaps, err;
        rlnx_fm_vm_stats(&mapped, &maps, &unmaps, &err);
        logf("fastmem", "VM aliases: %u pages mapped, %u maps, %u unmaps so far%s", mapped, maps, unmaps,
             err ? " - svcMapProcessMemory failed, VM accesses fault instead" : "");
        if (err) logf("fastmem", "VM alias error rc 0x%x", err);
        unsigned roMapped, roChanged, roFirst;  // RL-NX (Stage 16c): FM RO ALIAS pages and the checksum check
        rlnx_fm_vm_ro_stats(&roMapped, &roChanged, &roFirst);
        if (roChanged)
            logf("fastmem", "read-only VM pages: %u aliased now; %u changed while aliased (first %08X) - an F store or the pager wrote a read-only page",
                 roMapped, roChanged, unsigned(kVmBase + roFirst * 0x1000u));
        else
            logf("fastmem", "read-only VM pages: %u aliased now, none changed while aliased", roMapped);
    }
    fmVecStatus(false);  // RL-NX (Stage168)
    if (s_fmFaults == lastFaults) return;
    u32 top[8] = {};
    u32 nTop = 0;
    for (u32 i = 0; i < kFmSites; i++) {
        if (!s_fmSite[i].pc) continue;
        const u32 c = s_fmSite[i].rd + s_fmSite[i].wr;
        u32 k = nTop < 8 ? nTop++ : 7;
        if (k == 7 && nTop == 8 && c <= s_fmSite[top[7]].rd + s_fmSite[top[7]].wr) continue;
        top[k] = i;
        for (; k > 0 && c > s_fmSite[top[k - 1]].rd + s_fmSite[top[k - 1]].wr; k--) std::swap(top[k], top[k - 1]);
    }
    char line[512];
    int len = snprintf(line, sizeof line, "%llu faults in the last 30 s (%llu in all, %u sites, %llu undecoded); busiest (pc offset from the anchor: count):",
                       (unsigned long long)(s_fmFaults - lastFaults), (unsigned long long)s_fmFaults, s_fmUsed, (unsigned long long)s_fmBad);
    for (u32 i = 0; i < nTop && len < int(sizeof line) - 32; i++)
        len += snprintf(line + len, sizeof line - size_t(len), " %llx:%u",
                        (unsigned long long)(s_fmSite[top[i]].pc - reinterpret_cast<uintptr_t>(&rl_nx_prof_anchor)),
                        s_fmSite[top[i]].rd + s_fmSite[top[i]].wr);
    logf("fastmem", "%s", line);
    lastFaults = s_fmFaults;
    // RL-NX (Stage175): the full table goes to the SD card only while VM CENSUS is on. Written every 30 s from the game thread
    // it stopped the game for 50-65 ms each time (LOGS 12232026-112112: all 13 of its writes in play are in the hitch list).
    if (!g_vmCensus) return;
    if (FILE* f = fopen("sdmc:/switch/RogueLeader-NX/logs/fmcensus.txt", "w")) {
        fprintf(f, "# RL-NX fastmem faults: faulting pc + 4 (as a return address), 0, 0, reads, writes (cumulative)\n");
        fprintf(f, "anchor %llx\nlost %u\n", (unsigned long long)reinterpret_cast<uintptr_t>(&rl_nx_prof_anchor), s_fmLost);
        for (u32 i = 0; i < kFmSites; i++)
            if (s_fmSite[i].pc)
                fprintf(f, "%llx 0 0 %u %u\n", (unsigned long long)(s_fmSite[i].pc + 4), s_fmSite[i].rd, s_fmSite[i].wr);
        fclose(f);
    }
}
}  // namespace
#endif  // RL_NX_FASTMEM

// Game thread, once per vblank (gx_bridge.cpp vblank): writes the table every 1800 vblanks (30 s).
void vmCensusFrame() {
    vmCheckFrame();  // RL-NX (Stage 16h): VM CHECK, before the fastmem rows switch (both builds)
#if defined(RL_NX_FASTMEM)
    fmFrame();  // RL-NX (Stage 11)
    fmRoAliasFrame();  // RL-NX (Stage 16c): FM RO ALIAS row switches take effect here
#endif
    static u32 frames = 0;
    if (!g_vmCensus || ++frames < 1800) return;
    frames = 0;
    FILE* f = fopen("sdmc:/switch/RogueLeader-NX/logs/vmcensus.txt", "w");
    if (!f) return;
    fprintf(f, "# RL-NX VM census: return address, VM reads, VM writes, other slow reads, other slow writes (cumulative since VM CENSUS went on)\n");  // RL-NX (Stage 11): + other
    fprintf(f, "anchor %llx\nlost %u\n", (unsigned long long)reinterpret_cast<uintptr_t>(&rl_nx_prof_anchor), s_censusLost);
    for (u32 i = 0; i < kCensusSlots; i++)
        if (s_census[i].ra)
            fprintf(f, "%llx %u %u %u %u\n", (unsigned long long)s_census[i].ra, s_census[i].rd, s_census[i].wr, s_census[i].ord,
                    s_census[i].owr);  // RL-NX (Stage 11)
    fclose(f);
    logf("census", "VM census: %u sites written to logs/vmcensus.txt (%u hits lost)", s_censusUsed, s_censusLost);
}

// RL-NX (Stage 40): the routines as they were before SLOW LEAF; rdSlow/wrSlow below tail-call them.
namespace {
[[gnu::noinline]] RT_SLOWCC u32 rdSlowFull(u32 a, int n) {
    const u32 o = a - kVmStart;
    if (o < kVmLen) {
        const u8* p = g_vmRead[o >> 12];
        if (p && (a & 0xFFFu) <= 0x1000u - u32(n)) [[likely]] {
            rl_pm.vmRd++;
            RT_CENSUS(false);  // RL-NX (Stage 9)
            return rdBytes(p + (a & 0xFFFu), n);
        }
    } else if (a - kUncachedBase < kUncachedLen) {
        // RL-NX (Stage 3): the uncached view, no longer in the inline test (ctx.h inArena); same bytes as 0x80000000
        rl_pm.otherRd++;
        RT_CENSUS_ANY(false, a);  // RL-NX (Stage 11)
        return rdBytes(g_ram + (a - kUncachedBase), n);
    } else if (a - kLockedCacheBase < kLockedCacheLen) {
        rl_pm.lcRd++;  // RL-NX (Stage 11): not in the census - FASTMEM maps the locked cache, so F forms reach it directly
        return rdBytes(s_lockedCache + (a & (kLockedCacheLen - 1)), n);
    }
    RT_CENSUS_ANY(false, a);  // RL-NX (Stage 11): IO, a VM page miss, the rest
    return rdChain(a, n);
}

[[gnu::noinline]] RT_SLOWCC void wrSlowFull(u32 a, u32 v, int n) {
    const u32 o = a - kVmStart;
    if (o < kVmLen) {
        u8* p = g_vmWrite[o >> 12];
        if (p && (a & 0xFFFu) <= 0x1000u - u32(n)) [[likely]] {
            rl_pm.vmWr++;
            RT_CENSUS(true);  // RL-NX (Stage 9)
            return wrBytes(p + (a & 0xFFFu), v, n);
        }
    } else if (a - kUncachedBase < kUncachedLen) {
        rl_pm.otherWr++;  // RL-NX (Stage 3): the uncached view (see rdSlow)
        RT_CENSUS_ANY(true, a);  // RL-NX (Stage 11)
        return wrBytes(g_ram + (a - kUncachedBase), v, n);
    } else if (a - kLockedCacheBase < kLockedCacheLen) {
        rl_pm.lcWr++;  // RL-NX (Stage 11): not in the census (see rdSlow)
        return wrBytes(s_lockedCache + (a & (kLockedCacheLen - 1)), v, n);
    } else if ((a & 0xFFFFFFF8u) == 0xCC008000u) {
        RT_CENSUS_ANY(true, a);  // RL-NX (Stage 11): the gather pipe through a plain store
        // RL-NX (9.53): the gather pipe - append to the 32-byte buffer; gx_fifo.cpp bursts it when full. A null
        // g_gpLimit (oracle test, R2_DRAW_CALLER) sends the write down the old ioWrite -> gxFifoWrite path.
        u8* d = g_gpCur;
        if (d < g_gpLimit) [[likely]] {
            rl_pm.ioWr[8]++;
            wrBytes(d, v, n);  // the buffer has 64 bytes: a 4-byte write at offset 31 fits
            g_gpCur = d + n;
            if (d + n >= g_gpLimit) gxGatherBurst();
            return;
        }
    }
    RT_CENSUS_ANY(true, a);  // RL-NX (Stage 11): IO, a VM page miss, the rest
    wrChain(a, v, n);
}
}  // namespace

// RL-NX (Stage 40): SLOW LEAF. The full routines above call out (rdChain, the census, gxGatherBurst) with the normal
// convention, so Clang saves x9-x15 and more on entry - also for a VM TLB hit that calls nothing (Hoth profile, build
// 4658: 59 % of rdSlow's samples and 69 % of wrSlow's were on those saves and restores). With the row on, the common
// cases are answered here with no call at all, so there is nothing to save; every other access leaves by a tail call
// with its arguments and return address untouched. Same ranges, same bytes, same rl_pm counts as the full routines.
// A gather-pipe write that fills the 32-byte buffer goes to the full routine, which bursts it. With the row off the
// cost is one byte load and a branch in front of the full routine.
[[gnu::noinline]] RT_SLOWCC u32 rdSlow(u32 a, int n) {
    if (g_slowLeaf) {
        const u32 o = a - kVmStart;
        if (o < kVmLen) {
            const u8* p = g_vmRead[o >> 12];
            if (p && (a & 0xFFFu) <= 0x1000u - u32(n)) [[likely]] {
                rl_pm.vmRd++;
                return rdBytes(p + (a & 0xFFFu), n);
            }
        } else if (a - kLockedCacheBase < kLockedCacheLen) {
            rl_pm.lcRd++;
            return rdBytes(s_lockedCache + (a & (kLockedCacheLen - 1)), n);
        } else if (a - kUncachedBase < kUncachedLen) {
            rl_pm.otherRd++;
            return rdBytes(g_ram + (a - kUncachedBase), n);
        }
    }
    [[clang::musttail]] return rdSlowFull(a, n);
}

[[gnu::noinline]] RT_SLOWCC void wrSlow(u32 a, u32 v, int n) {
    if (g_slowLeaf) {
        const u32 o = a - kVmStart;
        if (o < kVmLen) {
            u8* p = g_vmWrite[o >> 12];
            if (p && (a & 0xFFFu) <= 0x1000u - u32(n)) [[likely]] {
                rl_pm.vmWr++;
                return wrBytes(p + (a & 0xFFFu), v, n);
            }
        } else if (a - kLockedCacheBase < kLockedCacheLen) {
            rl_pm.lcWr++;
            return wrBytes(s_lockedCache + (a & (kLockedCacheLen - 1)), v, n);
        } else if ((a & 0xFFFFFFF8u) == 0xCC008000u) {
            u8* d = g_gpCur;
            if (d + n < g_gpLimit) [[likely]] {  // room left afterwards: no burst (a null limit never passes)
                rl_pm.ioWr[8]++;
                wrBytes(d, v, n);
                g_gpCur = d + n;
                return;
            }
        } else if (a - kUncachedBase < kUncachedLen) {
            rl_pm.otherWr++;
            return wrBytes(g_ram + (a - kUncachedBase), v, n);
        }
    }
    [[clang::musttail]] return wrSlowFull(a, v, n);
}

// RL-NX (Stage 40): R2_SLOW_LEAF_TEST=1 - at the end of memInit, before game code, run the same accesses with SLOW LEAF off and on
// and compare the value read, every byte of the touched buffers, the pipe position and rl_pm. Two VM TLB entries point
// at scratch pages, so page-crossing accesses take the full routine's split path; the pipe points at a scratch buffer
// and stays short of a burst. Everything is put back afterwards.
namespace {
void slowLeafSelfTest() {
    constexpr u32 kBytes = 0x2000 + 0x4000 + 0x200 + 64;  // two VM pages, the locked cache, a RAM window, the pipe
    constexpr u32 kRamOff = 0x00200000u;
    static u8 vm[0x2000], pipe[64], before[kBytes], offState[kBytes];
    struct Part { u8* p; u32 n; };
    const Part parts[] = {{vm, 0x2000}, {s_lockedCache, 0x4000}, {g_ram + kRamOff, 0x200}, {pipe, 64}};
    auto save = [&](u8* to) { for (const Part& q : parts) { memcpy(to, q.p, q.n); to += q.n; } };
    auto load = [&](const u8* from) { for (const Part& q : parts) { memcpy(q.p, from, q.n); from += q.n; } };
    static u8 original[kBytes];
    save(original);
    const u32 page = (0x7FFFE000u - kVmStart) >> 12;
    u8* const oldR[2] = {g_vmRead[page], g_vmRead[page + 1]};
    u8* const oldW[2] = {g_vmWrite[page], g_vmWrite[page + 1]};
    g_vmRead[page] = g_vmWrite[page] = vm;
    g_vmRead[page + 1] = g_vmWrite[page + 1] = vm + 0x1000;
    u8* const oldCur = g_gpCur;
    u8* const oldLimit = g_gpLimit;
    const bool oldLeaf = g_slowLeaf;
    static RlPmCounters pm0, pmOff;
    pm0 = rl_pm;
    for (u32 i = 0, at = 0; i < 4; at += parts[i].n, i++)
        for (u32 j = 0; j < parts[i].n; j++) parts[i].p[j] = u8((at + j) * 13 + 0x5B);
    save(before);
    u32 cases = 0, failed = 0, firstBad = 0;
    auto one = [&](u32 a, int n, bool write, u32 pipeAt) {
        const u32 v = 0x91A2B3C4u ^ (a * 2654435761u);
        u32 got[2] = {};
        u8* cur[2] = {};
        bool same = true;
        for (int on = 0; on < 2; on++) {
            load(before);
            memset(&rl_pm, 0, sizeof rl_pm);
            g_gpCur = pipe + pipeAt;
            g_gpLimit = pipe + 32;
            g_slowLeaf = on != 0;
            if (write) wrSlow(a, v, n);
            else got[on] = rdSlow(a, n);
            cur[on] = g_gpCur;
            if (!on) {
                save(offState);
                pmOff = rl_pm;
            } else {
                u8* at = offState;
                for (const Part& q : parts) { same = same && !memcmp(at, q.p, q.n); at += q.n; }
                same = same && got[0] == got[1] && cur[0] == cur[1] && !memcmp(&pmOff, &rl_pm, sizeof rl_pm);
            }
        }
        cases++;
        if (!same) {
            if (!failed) firstBad = a;
            failed++;
        }
    };
    const u32 vmOffs[] = {0, 1, 2, 3, 0x7FF, 0xFF8, 0xFFC, 0xFFD, 0xFFE, 0xFFF, 0x1000, 0x1001, 0x1FF0, 0x1FFC};
    const u32 lcOffs[] = {0, 1, 2, 3, 0x1FFF, 0x2000, 0x3FF0, 0x3FFC};
    const u32 ramOffs[] = {0, 1, 2, 3, 0x7F, 0x100, 0x1F0};
    for (int n : {1, 2, 4})
        for (int write = 0; write < 2; write++) {
            for (u32 o : vmOffs) one(0x7FFFE000u + o, n, write, 0);
            for (u32 o : lcOffs) one(kLockedCacheBase + o, n, write, 0);
            for (u32 o : ramOffs) one(kUncachedBase + kRamOff + o, n, write, 0);
            if (write)
                for (u32 at = 0; at + u32(n) < 32; at++) one(0xCC008000u + (at & 7u), n, true, at);
        }
    g_slowLeaf = oldLeaf;
    g_gpCur = oldCur;
    g_gpLimit = oldLimit;
    g_vmRead[page] = oldR[0];
    g_vmRead[page + 1] = oldR[1];
    g_vmWrite[page] = oldW[0];
    g_vmWrite[page + 1] = oldW[1];
    load(original);
    rl_pm = pm0;
    logf("slow-leaf", "self-test: %u cases, %u failed (first %08X)", cases, failed, firstBad);
}
}  // namespace

void setSlowLeaf(bool on) {
    s_slowLeafWant = on;
    g_slowLeaf = on && !g_vmCensus;
    logf("slow-leaf", "SLOW LEAF %s (R2_SLOW_LEAF; at once; stands down while VM CENSUS is on)", on ? "on" : "off");
}
bool slowLeafOn() { return s_slowLeafWant; }

// aligned_alloc with an aligned size: newlib's is a thin wrapper over memalign.
static u8* allocAligned(size_t n, size_t align) {
#if defined(RL_NX_PCTEST) // RL-NX (Stage173)
    void* p = _aligned_malloc((n + align - 1) & ~(align - 1), align);
#else
    void* p = aligned_alloc(align, (n + align - 1) & ~(align - 1));
#endif
    return static_cast<u8*>(p);
}

#if defined(RL_NX_FASTMEM)
// RL-NX (Stage 16b): FAULT SELF-TEST. Build 2105 crashed at boot because rl_fm_slow could not decode a SIMD lane
// load (ld1 {v.s}[i]); Ryujinx never faulted at that site. At boot the last VM page is pointed at a host buffer
// (g_vmRead/g_vmWrite only - no window alias, so a window access there faults) and each instruction form the gen
// uses runs once against the window; the log line names any form whose result differs from the expected bytes.
// Not in the PROBE build: Ryujinx does not deliver guest data aborts (the raw accesses below would end it).
static void fmSelfTest() {
#if defined(RL_NX_FASTMEM_PROBE)
    logf("fastmem", "fault self-test: skipped (PROBE build)");
    return;
#endif
    alignas(16) static u8 buf[4096];
    for (u32 i = 0; i < 4096; i++) buf[i] = u8(i * 7 + 0x5A);
    const u32 page = (0x7FFFF000u - kVmStart) >> 12;
    u8* const oldR = g_vmRead[page];
    u8* const oldW = g_vmWrite[page];
    g_vmRead[page] = g_vmWrite[page] = buf;
    u8* const w = reinterpret_cast<u8*>(uintptr_t(g_rlFmBase + 0x7FFFF100ull));  // window address of buf + 0x100
    u8* const h = buf + 0x100;
    const u64 faults0 = s_fmFaults, bad0 = s_fmBad;
    s_fmSelfTesting = true;
    char failed[256] = "";
    u32 nFail = 0, nRun = 0;
    auto check = [&](const char* name, bool ok) {
        nRun++;
        if (ok) return;
        nFail++;
        const size_t l = strlen(failed);
        snprintf(failed + l, sizeof failed - l, " %s", name);
    };
    alignas(16) u8 v[32], e[32];
    {  // ld1 {v.s}[1]: lane 1 from memory, the other lanes kept
        memset(v, 0x11, 16);
        asm volatile("ldr q16, [%1]\n ld1 {v16.s}[1], [%2]\n str q16, [%0]" ::"r"(v), "r"(v), "r"(w) : "v16", "memory");
        memset(e, 0x11, 16);
        memcpy(e + 4, h, 4);
        check("ld1.s", !memcmp(v, e, 16));
    }
    {  // ld1 {v.d}[1]
        memset(v, 0x22, 16);
        asm volatile("ldr q16, [%1]\n ld1 {v16.d}[1], [%2]\n str q16, [%0]" ::"r"(v), "r"(v), "r"(w) : "v16", "memory");
        memset(e, 0x22, 16);
        memcpy(e + 8, h, 8);
        check("ld1.d", !memcmp(v, e, 16));
    }
    {  // ld1 {v.h}[3] and {v.b}[5]
        memset(v, 0x33, 16);
        asm volatile("ldr q16, [%1]\n ld1 {v16.h}[3], [%2]\n ld1 {v16.b}[5], [%3]\n str q16, [%0]" ::"r"(v), "r"(v), "r"(w),
                     "r"(w + 9) : "v16", "memory");
        memset(e, 0x33, 16);
        memcpy(e + 6, h, 2);
        e[5] = h[9];
        check("ld1.hb", !memcmp(v, e, 16));
    }
    {  // ld1r {v.2s}: both lanes, upper half cleared
        memset(v, 0x44, 16);
        asm volatile("ldr q16, [%1]\n ld1r {v16.2s}, [%2]\n str q16, [%0]" ::"r"(v), "r"(v), "r"(w) : "v16", "memory");
        memset(e, 0, 16);
        memcpy(e, h, 4);
        memcpy(e + 4, h, 4);
        check("ld1r", !memcmp(v, e, 16));
    }
    {  // ld1 {v.s}[0], [x], #4: post-index
        u8* p = w;
        memset(v, 0x55, 16);
        asm volatile("ldr q16, [%1]\n ld1 {v16.s}[0], [%0], #4\n str q16, [%1]" : "+r"(p) : "r"(v) : "v16", "memory");
        memset(e, 0x55, 16);
        memcpy(e, h, 4);
        check("ld1.post", !memcmp(v, e, 16) && p == w + 4);
    }
    {  // st1 {v.s}[1], st1 {v.d}[0], st1 {v.b}[2]
        for (u32 i = 0; i < 16; i++) v[i] = u8(0xA0 + i);
        asm volatile("ldr q16, [%0]\n st1 {v16.s}[1], [%1]\n st1 {v16.d}[0], [%2]\n st1 {v16.b}[2], [%3]" ::"r"(v), "r"(w + 0x20),
                     "r"(w + 0x30), "r"(w + 0x40) : "v16", "memory");
        check("st1", !memcmp(h + 0x20, v + 4, 4) && !memcmp(h + 0x30, v, 8) && h[0x40] == v[2]);
    }
    {  // st2 {v.2s, v.2s}: interleaved words
        for (u32 i = 0; i < 32; i++) v[i] = u8(0xC0 + i);
        asm volatile("ldr q16, [%0]\n ldr q17, [%0, #16]\n st2 {v16.2s, v17.2s}, [%1]" ::"r"(v), "r"(w + 0x50) : "v16", "v17", "memory");
        memcpy(e, v, 4);
        memcpy(e + 4, v + 16, 4);
        memcpy(e + 8, v + 4, 4);
        memcpy(e + 12, v + 20, 4);
        check("st2", !memcmp(h + 0x50, e, 16));
    }
    {  // ld1 {v.16b} and st1 {v.4s}: whole registers
        asm volatile("ld1 {v16.16b}, [%1]\n str q16, [%0]\n st1 {v16.4s}, [%2]" ::"r"(v), "r"(w + 0x60), "r"(w + 0x80) : "v16", "memory");
        check("ld1/st1.multi", !memcmp(v, h + 0x60, 16) && !memcmp(h + 0x80, h + 0x60, 16));
    }
    {  // ldr w post, str x pre, ldp x post, stp w pre, ldr q unsigned offset
        u8* p = w + 0x90;
        u32 a32 = 0;
        u64 b64 = 0x0123456789ABCDEFull, c0 = 0, c1 = 0;
        asm volatile("ldr %w0, [%1], #8" : "=r"(a32), "+r"(p)::"memory");
        bool ok = p == w + 0x98 && !memcmp(&a32, h + 0x90, 4);
        asm volatile("str %1, [%0, #8]!" : "+r"(p) : "r"(b64) : "memory");
        ok = ok && p == w + 0xA0 && !memcmp(h + 0xA0, &b64, 8);
        asm volatile("ldp %0, %1, [%2], #16" : "=r"(c0), "=r"(c1), "+r"(p)::"memory");
        ok = ok && p == w + 0xB0 && c0 == b64 && !memcmp(&c1, h + 0xA8, 8);
        const u32 s0 = 0xDEADBEEFu, s1 = 0xFEEDF00Du;
        asm volatile("stp %w1, %w2, [%0, #-8]!" : "+r"(p) : "r"(s0), "r"(s1) : "memory");
        ok = ok && p == w + 0xA8 && !memcmp(h + 0xA8, &s0, 4) && !memcmp(h + 0xAC, &s1, 4);
        asm volatile("ldr q16, [%1, #0x10]\n str q16, [%0]" ::"r"(v), "r"(w + 0xC0) : "v16", "memory");
        check("gpr.wb", ok && !memcmp(v, h + 0xD0, 16));
    }
    {  // RL-NX (Stage 16d): str w and st1 {v.s}[0] through the store window (window + 4 GiB)
        u8* const sw = w + (1ull << 32);
        const u32 s0 = 0x13579BDFu;
        for (u32 i = 0; i < 16; i++) v[i] = u8(0x70 + i);
        asm volatile("str %w1, [%0]\n ldr q16, [%2]\n st1 {v16.s}[2], [%3]" ::"r"(sw + 0xE0), "r"(s0), "r"(v), "r"(sw + 0xE8)
                     : "v16", "memory");
        check("st.storewin", !memcmp(h + 0xE0, &s0, 4) && !memcmp(h + 0xE8, v + 8, 4));
    }
    {  // RL-NX (Stage168): a GPR load and a scalar FP load must leave the other vector registers alone
        alignas(16) u8 in[32 * 16], out[32 * 16];
        for (u32 i = 0; i < sizeof in; i++) in[i] = u8(i * 13 + 7);
        u64 g = 0;
        const u64 lost0 = s_fmVecBad;
#define RL_Q(op, r) \
        op " q0, q1, [" r "]\n" op " q2, q3, [" r ", #32]\n" op " q4, q5, [" r ", #64]\n" op " q6, q7, [" r ", #96]\n" \
        op " q8, q9, [" r ", #128]\n" op " q10, q11, [" r ", #160]\n" op " q12, q13, [" r ", #192]\n" op " q14, q15, [" r ", #224]\n" \
        op " q16, q17, [" r ", #256]\n" op " q18, q19, [" r ", #288]\n" op " q20, q21, [" r ", #320]\n" op " q22, q23, [" r ", #352]\n" \
        op " q24, q25, [" r ", #384]\n" op " q26, q27, [" r ", #416]\n" op " q28, q29, [" r ", #448]\n" op " q30, q31, [" r ", #480]\n"
        asm volatile(RL_Q("ldp", "%[in]") "ldr %w[g], [%[w]]\n ldr s5, [%[w], #4]\n" RL_Q("stp", "%[out]")
                     : [g] "=&r"(g) : [in] "r"(in), [out] "r"(out), [w] "r"(w + 0x100)
                     : "memory", "v0", "v1", "v2", "v3", "v4", "v5", "v6", "v7", "v8", "v9", "v10", "v11", "v12", "v13", "v14",
                       "v15", "v16", "v17", "v18", "v19", "v20", "v21", "v22", "v23", "v24", "v25", "v26", "v27", "v28", "v29",
                       "v30", "v31");
#undef RL_Q
        memset(in + 5 * 16, 0, 16);
        memcpy(in + 5 * 16, h + 0x104, 4);
        check("vectors", !memcmp(in, out, sizeof in) && !memcmp(&g, h + 0x100, 4) && s_fmVecBad == lost0);
    }
    s_fmSelfTesting = false;
    g_vmRead[page] = oldR;
    g_vmWrite[page] = oldW;
    logf("fastmem", "fault self-test: %u forms, %u failed%s%s (%llu faults, %llu undecoded)", nRun, nFail, nFail ? ":" : "",
         failed, (unsigned long long)(s_fmFaults - faults0), (unsigned long long)(s_fmBad - bad0));
}
#endif

bool memInit() {
#if defined(RL_NX_FASTMEM)
    // RL-NX (Stage 11): FASTMEM - the arena and the locked cache inside the 4 GiB window (fastmem_switch.cpp)
    {
        const char* why = "";
        if (!rlnx_fastmem_map(&g_ram, kGuestRamSize + kArenaSlack, &s_lockedCache, kLockedCacheSize, &why)) {
            logf("mem", "FASTMEM: cannot map the guest window (%s); this NRO needs it - use the ordinary RL-NX.nro", why);
            return false;
        }
        logf("mem", "FASTMEM: window %llx, guest RAM at +0x80000000, locked cache at +0xE0000000, VM pages aliased as the game maps them%s; other guest addresses %s",
             g_rlFmBase, why[0] ? "" : ", uncached view at +0xC0000000",
             fmProbeOn() ? "go to rdSlow/wrSlow after a window map check (FM PROBE)"
                         : "fault into rdSlow/wrSlow"  // RL-NX: log the effective boot mode.
        );
        if (why[0]) logf("mem", "FASTMEM: %s", why);
        {  // RL-NX (Stage174): which page size the program and the game memory got, and what it is worth here
            char where[160]; double window = 0, small = 0;
            rlnx_pages_status(where, sizeof where);
            logf("pages", "%s", where);
            rlnx_fm_page_speed(&window, &small);
            logf("pages", "game memory: %.1f ns per scattered read in the window, %.1f ns through 4 KiB pages", window, small);
        }
        if (fmProbeOn()) {  // RL-NX: the probe must also boot without deliberate hardware faults.
            logf("fastmem", "fault self-test: skipped (FM PROBE checks the window map)");
        } else {
            fmSelfTest();  // RL-NX (Stage 16b): the fault decoder, once, before any game code
        }
    }
#else
    g_ram = allocAligned(kGuestRamSize + kArenaSlack, 0x10000);  // RL-NX (Stage 3): + slack (ctx.h inArena)
    if (!g_ram) {
        logf("mem", "cannot allocate the %u MiB guest RAM arena", kGuestRamSize >> 20);
        return false;
    }
    memset(g_ram, 0, kGuestRamSize + kArenaSlack);
    s_lockedCache = allocAligned(kLockedCacheSize, 0x1000);
    if (!s_lockedCache) return false;
    memset(s_lockedCache, 0, kLockedCacheSize);
#endif
    s_stacks = allocAligned(u64(kMaxFibers) * kFiberStackSize, 0x1000);
    if (!s_stacks) return false;
#if defined(R2_DECOMP)
    // RL-NX (Stage185): trial only: constants of the decompilation's functions that have no place in the game
    memcpy(memPtr(0x8F190000u), g_decompData, g_decompDataSize);
    logf("mem", "game code: %u functions from the decompilation, the rest recompiled", g_decompFunctions);
#endif
    logf("mem", "guest RAM %p (%u MiB, 0x%08X-0x%08X), stacks %p (%u x %u KiB), locked cache %p", g_ram,
         kGuestRamSize >> 20, kGuestRamBase, kGuestRamBase + kGuestRamSize - 1, s_stacks, kMaxFibers,
         unsigned(kFiberStackSize >> 10), s_lockedCache);
    // RL-NX (Stage 40): here, not in setSlowLeaf - the boot prefs run before guest RAM exists (build 4661 crashed).
    if (const char* e = getenv("R2_SLOW_LEAF_TEST"); e && *e == '1') slowLeafSelfTest();
    return true;
}

u8* fiberStackRegion() { return s_stacks; }

// A physical address (what the DMA engines and the GX FIFO use) as a host pointer. 0x80000000 is
// g_ram[0], so MEM1 and its heap extension are g_ram + phys, and the cached/uncached split is a
// property of the *guest* address only: the physical one is the same byte either way.
u8* physPtr(u32 phys, u32 len) {
    phys &= 0x3FFFFFFF;
    if (phys >= kMem1Mapped || len > kMem1Mapped - phys) return nullptr;
    return g_ram + phys;
}

// Save states hold host stacks with return addresses into the exe, so upstream pins the exe, the
// guest base and the stacks to fixed addresses. A Horizon process cannot choose its load address,
// so a state made on the Switch belongs to the session that made it (exeBase/exeHash 0 marks that).
HostLayout hostLayout() { return {0, 0, u64(g_ram), u64(s_stacks)}; }

void memSaveState(state::Writer& w) {
    w.section("MEM1");
    w.bytes(g_ram, kMem1Mapped);  // with the heap extension
    w.bytes(s_lockedCache, kLockedCacheSize);
    w.bytes(memPtr(kPortArena), kPortArenaSize);
}

void memLoadState(state::Reader& r) {
    r.section("MEM1");
    r.bytes(g_ram, kMem1Mapped);
    r.bytes(s_lockedCache, kLockedCacheSize);
    r.bytes(memPtr(kPortArena), kPortArenaSize);
}

}  // namespace rt
