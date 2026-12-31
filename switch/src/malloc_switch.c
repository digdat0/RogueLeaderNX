// RL-NX's heap allocator: dlmalloc 2.8.6 (switch/src/dlmalloc, public domain) in place of newlib's.
//
// Why: newlib's malloc is dlmalloc 2.6, whose large bins are sorted lists that malloc walks one chunk at a
// time. Over a session the frame-by-frame churn of Aurora's recorder and Dawn fills the 512-2559 byte bins
// with thousands of free chunks. Hardware logs 2026-11-20 (32 min of play): free chunks 4.7k -> 96k,
// the GX/FIFO thread's _malloc_r 5 -> 14 ms per frame, and the render worker waiting 5 -> 15 ms per frame
// on newlib's one heap lock while the other thread walked. FPS fell from 54 to 33-45 as play went on.
// dlmalloc 2.8 keeps large free chunks in bitwise tries (log time) and small ones in exact-size bins,
// so a request costs the same at minute 1 and minute 60.
// (This replaces the earlier --wrap=malloc that only skipped devkitA64's forced 32-byte memalign; blocks
// stay 16-byte aligned, as they were with that wrap.)
//
// How: this file defines every newlib malloc entry point (the plain names and the _r ones newlib calls
// internally, e.g. strdup -> _malloc_r), so the linker never pulls newlib's malloc objects
// (libc_a-mallocr.o and friends). build.sh fails the build if newlib's __malloc_av_ still links in.
// Memory still comes from libnx's heap through sbrk, under one libnx Mutex.
//
// Also counts calls and samples callers for the periodic "[dk] heap" line (switch/deko/device.cpp).
#include <errno.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include <sys/reent.h>
#include <unistd.h>
#include <switch.h>
#include "log_switch.h"  // rl_log_extra: the leak finder runs only with Extra logging on

// ---- dlmalloc configuration ------------------------------------------------------------------------
#define USE_DL_PREFIX 1         // dlmalloc's functions are dlmalloc/dlfree/...; the exports are below
#define HAVE_MMAP 0             // no mmap on Horizon: everything comes from sbrk
#define HAVE_MREMAP 0
#define HAVE_MORECORE 1
#define MORECORE sbrk           // libnx's heap (fake_heap_start..fake_heap_end), contiguous
#define MORECORE_CONTIGUOUS 1
#define MORECORE_CANNOT_TRIM 1  // never hand memory back: the heap is ours for the whole run anyway
#define DEFAULT_GRANULARITY ((size_t)1U << 20)  // grow the heap 1 MiB at a time
#undef MALLOC_ALIGNMENT                  // newlib's sys/config.h sets 16 too
#define MALLOC_ALIGNMENT ((size_t)16U)          // alignof(max_align_t) on AArch64
#define NO_MALLOC_STATS 1                       // malloc_stats would printf from inside the allocator
#define LACKS_SCHED_H 1
// A corrupt heap or a bad free crashes on the spot (Atmosphere crash report with the PC) instead of
// going through abort(), which this port wraps into a silent process exit (clang_tls_switch.c).
#define CORRUPTION_ERROR_ACTION(m) __builtin_trap()
#define USAGE_ERROR_ACTION(m, p) __builtin_trap()
// Locks: one libnx Mutex (kernel-arbitrated, sleeps instead of spinning: the GX, render and audio
// threads sit on different cores and priorities, and a spin lock could starve a lower-priority holder).
#define USE_LOCKS 2
#define MLOCK_T Mutex
#define INITIAL_LOCK(lk) (mutexInit(lk), 0)
#define DESTROY_LOCK(lk) (0)
#define ACQUIRE_LOCK(lk) (mutexLock(lk), 0)
#define RELEASE_LOCK(lk) mutexUnlock(lk)
#define TRY_LOCK(lk) mutexTryLock(lk)
static MLOCK_T malloc_global_mutex = 0;  // dlmalloc's global lock (initialisation, sbrk); 0 = unlocked

#include "dlmalloc/malloc-2.8.6.c"

// ---- the restart after an update (RL-NX Stage196) ----------------------------------------------------
// From rl_heap_begin_exit on, a block that is freed stays where it is and new ones come from fresh memory (sbrk), so
// neither can follow a damaged free list. The blocks carry dlmalloc's own size word: dlmalloc_usable_size reads them.
static unsigned char sHeapExit;
static Mutex sExitLock;
static uintptr_t sExitAt, sExitEnd;
static inline int heap_exiting(void) { return __builtin_expect(__atomic_load_n(&sHeapExit, __ATOMIC_ACQUIRE), 0); }
__attribute__((noinline)) static void* exit_alloc(size_t align, size_t n) {
  if (align < 16) align = 16;
  if ((align & (align - 1)) != 0 || n > ((size_t)1 << 40) || align > ((size_t)1 << 30)) { errno = ENOMEM; return NULL; }
  const size_t body = ((n + 15) & ~(size_t)15) + 16;  // usable: body - 8
  mutexLock(&sExitLock);
  uintptr_t p = (sExitAt + 16 + align - 1) & ~(uintptr_t)(align - 1);
  if (sExitAt == 0 || p + body > sExitEnd) {
    const size_t want = (body + align + 32 + ((size_t)16 << 20) - 1) & ~(((size_t)16 << 20) - 1);
    void* more = sbrk((ptrdiff_t)want);
    if (more == (void*)-1) { mutexUnlock(&sExitLock); errno = ENOMEM; return NULL; }
    sExitAt = ((uintptr_t)more + 15) & ~(uintptr_t)15;
    sExitEnd = (uintptr_t)more + want;
    p = (sExitAt + 16 + align - 1) & ~(uintptr_t)(align - 1);
  }
  sExitAt = p + body - 16;
  mutexUnlock(&sExitLock);
  ((size_t*)p)[-1] = body | 3;  // PINUSE | CINUSE
  return (void*)p;
}
static void* hx_malloc(size_t n) { return heap_exiting() ? exit_alloc(16, n) : dlmalloc(n); }
static void hx_free(void* p) { if (!heap_exiting()) dlfree(p); }
static void* hx_memalign(size_t a, size_t n) { return heap_exiting() ? exit_alloc(a, n) : dlmemalign(a, n); }
static void* hx_calloc(size_t c, size_t s) {
  if (!heap_exiting()) return dlcalloc(c, s);
  if (s != 0 && c > (size_t)-1 / s) { errno = ENOMEM; return NULL; }
  void* p = exit_alloc(16, c * s);
  if (p != NULL) memset(p, 0, c * s);
  return p;
}
static void* hx_realloc(void* p, size_t n) {
  if (!heap_exiting()) return dlrealloc(p, n);
  void* q = exit_alloc(16, n);
  if (q != NULL && p != NULL) {
    const size_t had = dlmalloc_usable_size(p);
    memcpy(q, p, had < n ? had : n);
  }
  return q;
}
static int hx_posix_memalign(void** out, size_t a, size_t n) {
  if (!heap_exiting()) return dlposix_memalign(out, a, n);
  void* p = exit_alloc(a, n);
  if (p == NULL) return ENOMEM;
  *out = p;
  return 0;
}
static void* hx_valloc(size_t n) { return hx_memalign(4096, n); }

// Walks every block and looks at what the allocator itself keeps in the free ones (sizes and links), the only bytes a stray
// write can be told by. Returns the number of blocks, or -1 with the first damaged one in `bad`:
// [0] its address [1] its size word [2] what is wrong (1 size, 2 the size kept behind it, 3 the flag behind it, 4.. link n - 4)
// [3..10] its first 64 bytes [11] the block before it [12] that one's size word [13..16] its first 32 bytes of data
long rl_heap_check(uint64_t bad[17]) {
  long blocks = 0;
  memset(bad, 0, 17 * sizeof(uint64_t));
  if (PREACTION(gm)) return 0;
  const uintptr_t lo = (uintptr_t)gm->least_addr;
  if (is_initialized(gm)) {
    for (msegmentptr s = &gm->seg; s != 0 && blocks >= 0; s = s->next) {
      const uintptr_t end = (uintptr_t)s->base + s->size;
      mchunkptr q = align_as_chunk(s->base), before = 0;
      while (segment_holds(s, q) && q != gm->top && q->head != FENCEPOST_HEAD) {
        const size_t sz = chunksize(q);
        int wrong = 0;
        if (sz < MIN_CHUNK_SIZE || (sz & 15) != 0 || sz > end - (uintptr_t)q) wrong = 1;
        else if (!is_inuse(q)) {
          const mchunkptr after = next_chunk(q);
          if (after->prev_foot != sz) wrong = 2;
          else if (pinuse(after)) wrong = 3;
          else if (q != gm->dv) {  // the spare block is in no list: its links are not kept
            const uintptr_t* link = (const uintptr_t*)&q->fd;  // fd, bk; and in large ones child 0, 1, parent
            const int links = is_small(sz) ? 2 : 5;
            for (int i = 0; i < links && !wrong; ++i) {
              const uintptr_t v = link[i];
              const int own = v >= (uintptr_t)gm && v < (uintptr_t)gm + sizeof(*gm);  // a list's head
              if (!own && !(v == 0 && i >= 2) && (v < lo || v >= end || (v & 15) != 0)) wrong = 4 + i;
            }
          }
        }
        if (wrong) {
          bad[0] = (uint64_t)(uintptr_t)q; bad[1] = q->head; bad[2] = (uint64_t)wrong;
          memcpy(&bad[3], q, 64);
          if (before) { bad[11] = (uint64_t)(uintptr_t)before; bad[12] = before->head; memcpy(&bad[13], chunk2mem(before), chunksize(before) >= 48 ? 32 : 16); }
          blocks = -1;
          break;
        }
        ++blocks;
        before = q;
        q = next_chunk(q);
      }
    }
  }
  POSTACTION(gm);
  return blocks;
}
#define dlmalloc hx_malloc
#define dlfree hx_free
#define dlmemalign hx_memalign
#define dlcalloc hx_calloc
#define dlrealloc hx_realloc
#define dlposix_memalign hx_posix_memalign
#define dlvalloc hx_valloc
#define dlpvalloc hx_valloc

// ---- statistics for the "[dk] heap" line ------------------------------------------------------------
// Relaxed counters: a few ns per call, read every 30 s.
static uint64_t sMallocCalls;
static uint64_t sFreeCalls;
// RL-NX (Stage136): 1/64 sampled blocks. Collisions drop samples.
// Sample p and TLS tag together under a nonblocking per-slot try lock.
static unsigned char trace136;
static struct { unsigned char busy; void* ptr; void* owner; } owners136[4096];
static uint64_t matches136, cross136, ordinal136;
void rl136heap(int enabled, uint64_t* v) {
    __atomic_store_n(&trace136,enabled,__ATOMIC_RELAXED);
    v[0]=__atomic_load_n(&sMallocCalls,__ATOMIC_RELAXED);
    v[1]=__atomic_load_n(&sFreeCalls,__ATOMIC_RELAXED);
    v[2]=__atomic_load_n(&matches136,__ATOMIC_RELAXED);
    v[3]=__atomic_load_n(&cross136,__ATOMIC_RELAXED);
}

// Caller sampling: every 256th allocation adds its return address to a small open-addressing table.
// Allocations through operator new pass the real caller (malloc_switch_new.cpp); for the rest it is the
// address malloc was called from. Lock-free (CAS on the key), so any thread may sample.
#define SAMPLE_EVERY 256u
#define SAMPLE_SLOTS 512u
static uintptr_t sSampleKey[SAMPLE_SLOTS];
static uint32_t sSampleCount[SAMPLE_SLOTS];
static uint32_t sSampleTick;

static void sample_caller(uintptr_t caller) {
  if ((__atomic_fetch_add(&sSampleTick, 1, __ATOMIC_RELAXED) & (SAMPLE_EVERY - 1)) != 0) {
    return;
  }
  uint32_t i = (uint32_t)((caller >> 2) * 2654435761u) & (SAMPLE_SLOTS - 1);
  for (uint32_t probe = 0; probe < 16; ++probe, i = (i + 1) & (SAMPLE_SLOTS - 1)) {
    uintptr_t key = __atomic_load_n(&sSampleKey[i], __ATOMIC_RELAXED);
    if (key == 0) {
      uintptr_t expected = 0;
      // claim the empty slot; if another thread got there first, use what it wrote
      key = __atomic_compare_exchange_n(&sSampleKey[i], &expected, caller, 0, __ATOMIC_RELAXED,
                                        __ATOMIC_RELAXED)
                ? caller
                : expected;
    }
    if (key == caller) {
      __atomic_fetch_add(&sSampleCount[i], 1, __ATOMIC_RELAXED);
      return;
    }
  }
  // neighbourhood full: drop the sample (the report is for the big callers, not all of them)
}

// ---- per-thread small-block tcache (RL-NX Stage135) -------------------------------------------------
// Eliminates global dlmalloc Mutex (svcArbitrateLock) contention across R0/R1/R2/R5/Audio on small
// allocations (<= 1024 B: std::deque, std::string, std::shared_ptr, absl::flat_hash_map, etc.).
// Only an 8-byte pointer lives in .tbss; each thread's RlTcache struct is allocated lazily from dlmalloc.
#define TCACHE_BINS 16
#define TCACHE_MAX_BIN 32
static const uint16_t kTcacheSizes[TCACHE_BINS] = {
    16, 32, 48, 64, 80, 96, 112, 128, 160, 192, 224, 256, 384, 512, 768, 1024
};
struct RlTcache {
  void* head[TCACHE_BINS];
  uint16_t count[TCACHE_BINS];
  uint32_t allocBatch;
  uint32_t freeBatch;
};
static __thread struct RlTcache* t_tcache = NULL;

static inline struct RlTcache* tcache_get(void) {
  struct RlTcache* tc = t_tcache;
  if (__builtin_expect(tc == NULL, 0)) {
    tc = (struct RlTcache*)dlmalloc(sizeof(struct RlTcache));
    if (tc != NULL) {
      memset(tc, 0, sizeof(*tc));
      t_tcache = tc;
    }
  }
  return tc;
}

static inline int tcache_class_alloc(size_t n) {
  if (n == 0 || n > 1024) return -1;
  if (n <= 128) return (int)((n - 1) >> 4);
  if (n <= 256) return 8 + (int)((n - 129) >> 5);
  if (n <= 512) return 12 + (int)((n - 257) >> 7);
  return 14 + (int)((n - 513) >> 8);
}

static inline int tcache_class_free(size_t u) {
  if (u < 16 || u > 1040) return -1;
  if (u < 144) return (int)((u >> 4) - 1);
  if (u < 160) return 7;
  if (u < 288) return 8 + (int)((u - 160) >> 5);
  if (u < 384) return 11;
  if (u < 512) return 12;
  if (u < 768) return 13;
  if (u < 1024) return 14;
  return 15;
}

void* rl_tcache_alloc(size_t n) {
  const int c = tcache_class_alloc(n);
  if (c >= 0) {
    struct RlTcache* tc = tcache_get();
    if (__builtin_expect(tc != NULL, 1)) {
      void* p = tc->head[c];
      if (__builtin_expect(p != NULL, 1)) {
        tc->head[c] = *(void**)p;
        tc->count[c]--;
        return p;
      }
    }
    return dlmalloc(kTcacheSizes[c]);
  }
  return dlmalloc(n);
}

static inline void rl_tcache_free(void* p) {
  if (__builtin_expect(p == NULL, 0)) return;
  const size_t u = dlmalloc_usable_size(p);
  const int c = tcache_class_free(u);
  if (c >= 0) {
    struct RlTcache* tc = tcache_get();
    if (__builtin_expect(tc != NULL && tc->count[c] < TCACHE_MAX_BIN, 1)) {
      *(void**)p = tc->head[c];
      tc->head[c] = p;
      tc->count[c]++;
      return;
    }
  }
  dlfree(p);
}

// RL-NX (Stage196): see "the restart after an update" above. The calling thread's own cache is emptied and shut as well.
void rl_heap_begin_exit(void) {
  struct RlTcache* tc = t_tcache;
  if (tc != NULL) {
    memset(tc->head, 0, sizeof(tc->head));
    for (int i = 0; i < TCACHE_BINS; ++i) tc->count[i] = TCACHE_MAX_BIN;
  }
  __atomic_store_n(&sHeapExit, 1, __ATOMIC_RELEASE);
}

// Counts one allocation made for `caller` (also used by the operator new replacements).
void rl_heap_note_alloc(uintptr_t caller) {
  struct RlTcache* tc = t_tcache;
  if (__builtin_expect(tc != NULL, 1)) {
    if (++tc->allocBatch >= 64u) {
      __atomic_fetch_add(&sMallocCalls, tc->allocBatch, __ATOMIC_RELAXED);
      tc->allocBatch = 0;
    }
  } else {
    __atomic_fetch_add(&sMallocCalls, 1, __ATOMIC_RELAXED);
  }
  sample_caller(caller);
}

// ---- live-allocation tracking (leak finder) ----------------------------------------------------------
// The caller samples above count allocations, not what stays allocated. A leak shows as a steady rise of
// "in use" (hardware 2026-11-21: 1.7 -> 3.0 GB over 85 min, then deko3d's out-of-memory abort). Every
// 64th allocation is also remembered here (pointer, size, caller) until it is freed, so the heap line
// can rank callers by how much of what they allocated is still live, against the first report.
// Lock-free open addressing on the pointer: a slot is 0 (never used), 1 (freed, reusable) or a pointer.
// free() looks its pointer up (up to 8 probes, a few ns); a full neighbourhood drops the sample.
#define TRACK_EVERY 64u
#define TRACK_SLOTS (1u << 17)  // 128k samples = 8M allocations still live before samples drop
#define TRACK_PROBES 8u
static uintptr_t sTrackPtr[TRACK_SLOTS];
static uintptr_t sTrackSite[TRACK_SLOTS];
static uint32_t sTrackSize[TRACK_SLOTS];
static uint32_t sTrackTick;
static uint32_t sTrackDropped;

static inline uint32_t track_hash(uintptr_t p) { return (uint32_t)((p >> 4) * 2654435761u) & (TRACK_SLOTS - 1); }

// Remembers allocation p (n bytes, for caller) if it is the sampled one.
// Only with the - menu's Extra logging on (log_switch.h): off, an allocation costs one flag load here, and
// free()'s lookup ends at the first probe once the table has emptied.
static inline void trace_owner136(void* p, int alloc) {
    if(!__atomic_load_n(&trace136,__ATOMIC_RELAXED) || !p) return;
    unsigned i=(((uintptr_t)p>>4)^((uintptr_t)p>>16))&4095;
    if(__atomic_test_and_set(&owners136[i].busy,__ATOMIC_ACQUIRE)) return;
    if(alloc) {
        owners136[i].ptr=(__atomic_fetch_add(&ordinal136,1,__ATOMIC_RELAXED)&63)?NULL:p;
        owners136[i].owner=&t_tcache;
    } else if(owners136[i].ptr==p) {
        __atomic_fetch_add(&matches136,1,__ATOMIC_RELAXED);
        if(owners136[i].owner!=&t_tcache) __atomic_fetch_add(&cross136,1,__ATOMIC_RELAXED);
        owners136[i].ptr=NULL;
    }
    __atomic_clear(&owners136[i].busy,__ATOMIC_RELEASE);
}
void rl_heap_track(void* p, size_t n, uintptr_t caller) {
  trace_owner136(p,1);
  if (p == NULL || !rl_log_extra() ||(__atomic_fetch_add(&sTrackTick, 1, __ATOMIC_RELAXED) & (TRACK_EVERY - 1)) != 0) {
    return;
  }
  uint32_t i = track_hash((uintptr_t)p);
  for (uint32_t probe = 0; probe < TRACK_PROBES; ++probe, i = (i + 1) & (TRACK_SLOTS - 1)) {
    uintptr_t cur = __atomic_load_n(&sTrackPtr[i], __ATOMIC_RELAXED);
    // claim a never-used or freed slot; the size and site go in before the pointer is published
    if (cur <= 1) {
      sTrackSite[i] = caller;
      sTrackSize[i] = n > 0xffffffffu ? 0xffffffffu : (uint32_t)n;
      if (__atomic_compare_exchange_n(&sTrackPtr[i], &cur, (uintptr_t)p, 0, __ATOMIC_RELEASE,
                                      __ATOMIC_RELAXED)) {
        return;
      }
    }
  }
  __atomic_fetch_add(&sTrackDropped, 1, __ATOMIC_RELAXED);
}

// Forgets p if it was sampled (called before the block is freed or moved by realloc).
static inline void track_forget(void* p) {
  uint32_t i = track_hash((uintptr_t)p);
  for (uint32_t probe = 0; probe < TRACK_PROBES; ++probe, i = (i + 1) & (TRACK_SLOTS - 1)) {
    uintptr_t cur = __atomic_load_n(&sTrackPtr[i], __ATOMIC_RELAXED);
    if (cur == (uintptr_t)p) {
      __atomic_compare_exchange_n(&sTrackPtr[i], &cur, (uintptr_t)1, 0, __ATOMIC_RELAXED, __ATOMIC_RELAXED);
      return;
    }
    if (cur == 0) return;  // a never-used slot ends the chain: p was not sampled
  }
}

// Per-caller live bytes: the first report's values are the baseline, later reports rank the growth.
#define SITE_SLOTS 4096u
static uintptr_t sSiteKey[SITE_SLOTS];
static uint64_t sSiteLive[SITE_SLOTS];  // sampled live bytes, summed at the current report
static uint64_t sSiteBase[SITE_SLOTS];  // the same at the first report (0 for callers first seen later)
static int sSiteHaveBase;

static uint32_t site_slot(uintptr_t site) {
  uint32_t i = (uint32_t)((site >> 2) * 2654435761u) & (SITE_SLOTS - 1);
  for (uint32_t probe = 0; probe < SITE_SLOTS; ++probe, i = (i + 1) & (SITE_SLOTS - 1)) {
    if (sSiteKey[i] == site || sSiteKey[i] == 0) {
      sSiteKey[i] = site;
      return i;
    }
  }
  return 0;  // table full (4096 distinct callers): lumps the rest into slot 0
}

// Image base for printing callers as .elf addresses (the PIE image is linked at 0): the start of the
// code segment this function lives in.
static uintptr_t image_base(void) {
  static uintptr_t base;
  if (base == 0) {
    MemoryInfo mi;
    u32 pi;
    if (R_SUCCEEDED(svcQueryMemory(&mi, &pi, (u64)(uintptr_t)&image_base))) {
      base = (uintptr_t)mi.addr;
    }
  }
  return base;
}

// Snapshot for switch/deko/device.cpp: totals since start, heap sizes, and the top sampled callers since
// the last call (as .elf addresses; resolve with aarch64-none-elf-addr2line -f -C -e debug/RL-NX-HHMM.elf).
// Takes the heap lock and walks every chunk (dlmallinfo): call it rarely.
struct RlHeapStats {
  uint64_t mallocCalls, freeCalls;
  size_t footprint, inUse, freeInside, freeChunks, topFree;
  uintptr_t topCaller[8];
  uint32_t topCount[8];
  uint32_t sampleEvery;
  // leak finder: the 8 callers whose live memory grew most since the first report (estimated bytes, i.e.
  // sampled bytes x TRACK_EVERY), all sampled live memory, and samples dropped for a full table
  uintptr_t growCaller[8];
  int64_t growBytes[8];
  uint64_t trackedLive;
  uint32_t trackDropped;
};
void rl_heap_stats(struct RlHeapStats* out) {
  memset(out, 0, sizeof(*out));
  out->mallocCalls = __atomic_load_n(&sMallocCalls, __ATOMIC_RELAXED);
  out->freeCalls = __atomic_load_n(&sFreeCalls, __ATOMIC_RELAXED);
  const struct mallinfo mi = dlmallinfo();
  out->footprint = dlmalloc_footprint();
  out->inUse = mi.uordblks;
  out->freeInside = mi.fordblks;
  out->freeChunks = mi.ordblks;
  out->topFree = mi.keepcost;
  out->sampleEvery = SAMPLE_EVERY;
  // take the counts (reset them to 0) and keep the 8 largest
  const uintptr_t base = image_base();
  for (uint32_t i = 0; i < SAMPLE_SLOTS; ++i) {
    const uint32_t n = __atomic_exchange_n(&sSampleCount[i], 0, __ATOMIC_RELAXED);
    if (n == 0) continue;
    const uintptr_t key = __atomic_load_n(&sSampleKey[i], __ATOMIC_RELAXED);
    for (int k = 0; k < 8; ++k) {
      if (n > out->topCount[k]) {
        memmove(&out->topCount[k + 1], &out->topCount[k], (size_t)(7 - k) * sizeof(out->topCount[0]));
        memmove(&out->topCaller[k + 1], &out->topCaller[k], (size_t)(7 - k) * sizeof(out->topCaller[0]));
        out->topCount[k] = n;
        out->topCaller[k] = key - base;
        break;
      }
    }
  }
  // leak finder: sum the live samples per caller (one pass over the table, ~1 ms every 30 s). The first
  // report after Extra logging is switched on becomes the new baseline, so growth counts from then.
  static int sTrackWasOn;
  const int trackOn = rl_log_extra();
  if (trackOn && !sTrackWasOn) sSiteHaveBase = 0;
  sTrackWasOn = trackOn;
  for (uint32_t s = 0; s < SITE_SLOTS; ++s) sSiteLive[s] = 0;
  for (uint32_t i = 0; i < TRACK_SLOTS; ++i) {
    const uintptr_t p = __atomic_load_n(&sTrackPtr[i], __ATOMIC_ACQUIRE);
    if (p <= 1) continue;
    sSiteLive[site_slot(sTrackSite[i])] += sTrackSize[i];
    out->trackedLive += (uint64_t)sTrackSize[i] * TRACK_EVERY;
  }
  for (uint32_t s = 0; s < SITE_SLOTS; ++s) {
    if (sSiteKey[s] == 0) continue;
    if (!sSiteHaveBase) sSiteBase[s] = sSiteLive[s];
    const int64_t grow = ((int64_t)sSiteLive[s] - (int64_t)sSiteBase[s]) * (int64_t)TRACK_EVERY;
    for (int k = 0; k < 8; ++k) {
      if (grow > out->growBytes[k]) {
        memmove(&out->growBytes[k + 1], &out->growBytes[k], (size_t)(7 - k) * sizeof(out->growBytes[0]));
        memmove(&out->growCaller[k + 1], &out->growCaller[k], (size_t)(7 - k) * sizeof(out->growCaller[0]));
        out->growBytes[k] = grow;
        out->growCaller[k] = sSiteKey[s] - base;
        break;
      }
    }
  }
  sSiteHaveBase = 1;
  out->trackDropped = __atomic_load_n(&sTrackDropped, __ATOMIC_RELAXED);
}

// ---- exported entry points (newlib's names) ---------------------------------------------------------
#define CALLER ((uintptr_t)__builtin_return_address(0))

// Each allocating entry point counts the call, samples the caller, and offers the block to the leak finder.
void* malloc(size_t n) {
  rl_heap_note_alloc(CALLER);
  void* p = rl_tcache_alloc(n);
  rl_heap_track(p, n, CALLER);
  return p;
}
void free(void* p) {
  if (p != NULL) {
    trace_owner136(p,0);
    struct RlTcache* tc = t_tcache;
    if (__builtin_expect(tc != NULL, 1)) {
      if (++tc->freeBatch >= 64u) {
        __atomic_fetch_add(&sFreeCalls, tc->freeBatch, __ATOMIC_RELAXED);
        tc->freeBatch = 0;
      }
    } else {
      __atomic_fetch_add(&sFreeCalls, 1, __ATOMIC_RELAXED);
    }
    if (__builtin_expect(rl_log_extra(), 0)) track_forget(p);
    rl_tcache_free(p);
  }
}
void* calloc(size_t count, size_t size) {
  rl_heap_note_alloc(CALLER);
  const size_t total = count * size;
  void* p;
  if (count != 0 && total / count == size && total <= 1024) {
    p = rl_tcache_alloc(total);
    if (p != NULL) memset(p, 0, total);
  } else {
    p = dlcalloc(count, size);
  }
  rl_heap_track(p, total, CALLER);
  return p;
}
// realloc may move the block: the old pointer is forgotten first, the result is offered again.
void* realloc(void* p, size_t n) {
  rl_heap_note_alloc(CALLER);
  if (p != NULL) track_forget(p);
  void* q = dlrealloc(p, n);
  rl_heap_track(q, n, CALLER);
  return q;
}
void* reallocf(void* p, size_t n) {
  rl_heap_note_alloc(CALLER);
  if (p != NULL) track_forget(p);
  void* q = dlrealloc(p, n);
  if (q == NULL && n != 0) dlfree(p);  // reallocf frees the old block when it fails
  rl_heap_track(q, n, CALLER);
  return q;
}
void* memalign(size_t align, size_t n) {
  rl_heap_note_alloc(CALLER);
  void* p = dlmemalign(align, n);
  rl_heap_track(p, n, CALLER);
  return p;
}
void* aligned_alloc(size_t align, size_t n) {
  rl_heap_note_alloc(CALLER);
  void* p = dlmemalign(align, n);
  rl_heap_track(p, n, CALLER);
  return p;
}
int posix_memalign(void** out, size_t align, size_t n) {
  rl_heap_note_alloc(CALLER);
  const int rc = dlposix_memalign(out, align, n);
  if (rc == 0) rl_heap_track(*out, n, CALLER);
  return rc;
}
void* valloc(size_t n) {
  rl_heap_note_alloc(CALLER);
  void* p = dlvalloc(n);
  rl_heap_track(p, n, CALLER);
  return p;
}
void* pvalloc(size_t n) {
  rl_heap_note_alloc(CALLER);
  void* p = dlpvalloc(n);
  rl_heap_track(p, n, CALLER);
  return p;
}
void cfree(void* p) { free(p); }
size_t malloc_usable_size(void* p) { return dlmalloc_usable_size(p); }
struct mallinfo mallinfo(void) { return dlmallinfo(); }  // same 10 size_t fields as newlib's struct
int malloc_trim(size_t pad) { return dlmalloc_trim(pad); }
int mallopt(int param, int value) { return dlmallopt(param, value); }
void malloc_stats(void) {}  // NO_MALLOC_STATS: the "[dk] heap" line reports instead

// newlib's reentrant forms (newlib's own code calls these directly); the reent argument is unused.
void* _malloc_r(struct _reent* r, size_t n) {
  (void)r;
  rl_heap_note_alloc(CALLER);
  void* p = rl_tcache_alloc(n);
  rl_heap_track(p, n, CALLER);
  return p;
}
void _free_r(struct _reent* r, void* p) {
  (void)r;
  free(p);
}
void* _calloc_r(struct _reent* r, size_t count, size_t size) {
  (void)r;
  return calloc(count, size);
}
void* _realloc_r(struct _reent* r, void* p, size_t n) {
  (void)r;
  rl_heap_note_alloc(CALLER);
  if (p != NULL) track_forget(p);
  void* q = dlrealloc(p, n);
  rl_heap_track(q, n, CALLER);
  return q;
}
void* _reallocf_r(struct _reent* r, void* p, size_t n) {
  (void)r;
  return reallocf(p, n);
}
void* _memalign_r(struct _reent* r, size_t align, size_t n) {
  (void)r;
  rl_heap_note_alloc(CALLER);
  void* p = dlmemalign(align, n);
  rl_heap_track(p, n, CALLER);
  return p;
}
void* _valloc_r(struct _reent* r, size_t n) {
  (void)r;
  return valloc(n);
}
void* _pvalloc_r(struct _reent* r, size_t n) {
  (void)r;
  return pvalloc(n);
}
size_t _malloc_usable_size_r(struct _reent* r, void* p) {
  (void)r;
  return dlmalloc_usable_size(p);
}
struct mallinfo _mallinfo_r(struct _reent* r) {
  (void)r;
  return dlmallinfo();
}
int _malloc_trim_r(struct _reent* r, size_t pad) {
  (void)r;
  return dlmalloc_trim(pad);
}
int _mallopt_r(struct _reent* r, int param, int value) {
  (void)r;
  return dlmallopt(param, value);
}
void _malloc_stats_r(struct _reent* r) { (void)r; }
