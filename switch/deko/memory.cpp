// This Source Code Form is subject to the terms of the Mozilla Public License, v. 2.0. If a copy of
// the MPL was not distributed with this file, You can obtain one at https://mozilla.org/MPL/2.0/.
// Adapted from SwitchWakerHD (https://github.com/centollOS/SwitchWakerHD) at df8fbde:
// runtime/src/gfx/deko/memory.cpp.
// deko3d memory (dk.h): the per-frame stream and command memory rings with a fence per frame, the
// image heap (64 MiB chunks, first-fit suballocation, frees deferred until the GPU is past the
// frame), blocks of their own (Aurora's staging, oversized uploads), the shader code block, the
// descriptor sets and the query block. The rings and fences are the render worker's; the image heap,
// the blocks and the code block are thread-safe (Aurora creates textures on its FIFO thread).
#include "dk.h"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <atomic>
#include <malloc.h>
#include <mutex>
#include <utility>
#include <vector>

extern "C" void kartpad_deko_log_failure_context();
extern "C" void kartpad_log_flush_sync(void);

namespace swdk {
namespace {

// The blocks make_block created and destroy_block hasn't destroyed yet (see destroy_block).
std::mutex g_liveBlocksMutex;
std::vector<DkMemBlock> g_liveBlocks;
void destroy_block(DkMemBlock b);

// deko3d aborts the process when a creation fails and never returns null: the line before names
// what was being created
DkMemBlock make_block(uint32_t size, uint32_t flags, const char* what) {
    dklog("creating a memory block: %s, %u KiB (flags 0x%X)", what, size >> 10, flags);
    log_flush();
    DkMemBlockMaker m;
    dkMemBlockMakerDefaults(&m, R.device, size);
    m.flags = flags;
    DkMemBlock b = dkMemBlockCreate(&m);
    dklog("memory block: %s at GPU address 0x%llX", what, (unsigned long long)dkMemBlockGetGpuAddr(b));
    {
        std::lock_guard<std::mutex> lock(g_liveBlocksMutex);
        g_liveBlocks.push_back(b);  // memory_release_all destroys whatever is still here at Restart
    }
    return b;
}

// Every block that exists, for memory_release_all. A block's heap pages stay locked to the GPU until
// it is destroyed, and hbloader reads the next NRO into that heap: one left over makes its code mapping
// fail (hbl aborts with 2001-0106, InvalidCurrentMemory; MKDD-NX's gfx_close hit the same).
// Every destroy in this file goes through destroy_block so the list stays exact.
void destroy_block(DkMemBlock b) {
    {
        std::lock_guard<std::mutex> lock(g_liveBlocksMutex);
        auto it = std::find(g_liveBlocks.begin(), g_liveBlocks.end(), b);
        if (it != g_liveBlocks.end()) {
            *it = g_liveBlocks.back();  // order doesn't matter: swap with the last and drop it
            g_liveBlocks.pop_back();
        }
    }
    dkMemBlockDestroy(b);
}

constexpr uint32_t align_up(uint32_t v, uint32_t a) { return (v + a - 1) / a * a; }

// RL-NX (Stage79): Keep resource charges alive through the same fence as their actual blocks.
struct RetiredBlock { DkMemBlock block; std::shared_ptr<const void> lifetime; };

// ---- per-frame slots: a fence, a stream slice and a command memory slice each
struct Slot {
    DkFence fence{};      // after the commands of the frame that used the slot last
    bool fenced = false;  // signalled once (an unused DkFence is not waited for)
    uint64_t frame = 0;   // that frame
    uint32_t streamUsed = 0;
    uint32_t cmdUsed = 0;  // command memory fed from the slice
    // blocks created when the slice ran out; fed again the next time the slot runs out
    std::vector<std::pair<DkMemBlock, uint32_t>> cmdOverflow;
    size_t cmdOverflowUsed = 0;
    std::vector<ImageAlloc> retired;   // image memory freed while the slot's frame was recorded
    std::vector<RetiredBlock> retiredBlocks; // RL-NX:
};
Slot g_slots[kFrames];
uint32_t g_slot = 0;
bool g_fencePending = false;  // frame_end recorded the slot's signal; not yet submitted
bool g_inFrame = false;
DkMemBlock g_stream = nullptr, g_cmdMem = nullptr, g_code = nullptr, g_descriptors = nullptr;
uint8_t* g_streamCpu = nullptr;
DkGpuAddr g_streamGpu = 0;
uint64_t g_cmdFedThisFrame = 0;
MemoryStats g_stats;

// The fences are written by the queue at submit and polled by frame_done: both under this lock.
std::mutex g_fenceMutex;
std::atomic<uint64_t> g_completed{0};

std::mutex g_codeMutex;
uint32_t g_codeUsed = 0;

// frees from other threads, handed to the render worker's next frame
std::mutex g_deferredMutex;
std::vector<ImageAlloc> g_deferredImages;
std::vector<RetiredBlock> g_deferredBlocks; // RL-NX:

// The command buffer asks for memory during a frame (frame_begin feeds the first 64 KB): the next
// 64 KB of this frame's slice, then the slot's overflow blocks.
void add_cmd_memory(void*, DkCmdBuf cmd, size_t minReqSize) {
    Slot& s = g_slots[g_slot];
    const uint32_t want = align_up(uint32_t(std::max<size_t>(minReqSize, kCmdChunk)), DK_MEMBLOCK_ALIGNMENT);
    if (s.cmdUsed + want <= kCmdSliceSize) {
        dkCmdBufAddMemory(cmd, g_cmdMem, g_slot * kCmdSliceSize + s.cmdUsed, want);
        s.cmdUsed += want;
        g_cmdFedThisFrame += want;
        return;
    }
    if (s.cmdOverflowUsed == 0) g_stats.cmdOverflows++;  // the frame's first overflow
    while (s.cmdOverflowUsed < s.cmdOverflow.size()) {
        auto [block, size] = s.cmdOverflow[s.cmdOverflowUsed++];
        if (size < want) continue;
        dkCmdBufAddMemory(cmd, block, 0, size);
        g_cmdFedThisFrame += size;
        return;
    }
    const uint32_t size = std::max<uint32_t>(want, 1u << 20);
    dklog("command memory: frame %llu needs more than its %u MiB slice; a %u KiB block for slot %u",
          (unsigned long long)R.frame + 1, kCmdSliceSize >> 20, size >> 10, g_slot);
    DkMemBlock b = make_block(size, DkMemBlockFlags_CpuUncached | DkMemBlockFlags_GpuCached, "command overflow");
    s.cmdOverflow.push_back({b, size});
    s.cmdOverflowUsed = s.cmdOverflow.size();
    dkCmdBufAddMemory(cmd, b, 0, size);
    g_cmdFedThisFrame += size;
}

// ---- image heap (g_heapMutex)
struct Chunk {
    DkMemBlock block;
    uint32_t size;
    std::vector<std::pair<uint32_t, uint32_t>> free;  // offset, size; sorted by offset
};
std::mutex g_heapMutex;
std::vector<Chunk> g_chunks;

// RL-NX (Stage171): set when a whole chunk did not fit; Aurora then empties its texture cache (rlnxTakeLowImageMemory).
std::atomic<int> g_lowImageMemory{0};
constexpr size_t kHeapKeep = 48u << 20; // RL-NX (Stage177)

// RL-NX (Stage171): deko3d ends the process when an allocation fails, so ask the heap first. The heap is fragmented
// long before it is full: down to a chunk that just holds the image, smaller ones are as good.
uint32_t chunk_size_that_fits(uint32_t size, uint32_t need) {
    for (;;) {
        if (void* p = memalign(DK_MEMBLOCK_ALIGNMENT, size)) {
            // RL-NX (Stage177): a chunk that takes the last of the heap leaves nothing for the next small allocation
            // (LOGS 12232026-180026). Short of the reserve: only what this image needs, and the texture caches go.
            void* rest = malloc(kHeapKeep);
            asm volatile("" : "+r"(rest), "+r"(p)); // a compiler may drop an unused malloc and call it a success
            free(rest);
            free(p);
            if (rest) return size;
            g_lowImageMemory.store(1, std::memory_order_relaxed);
            dklog("image heap: under %zu MiB left after a chunk of %u KiB; taking %u KiB", kHeapKeep >> 20, size >> 10,
                  std::min(size, std::max(need, 4u << 20)) >> 10);
            return std::min(size, std::max(need, 4u << 20));
        }
        g_lowImageMemory.store(1, std::memory_order_relaxed);
        if (size <= need) return need;  // (deko3d reports the failure)
        dklog("image heap: no room for a chunk of %u KiB, trying a smaller one", size >> 10);
        size = std::max(need, align_up(size / 2, DK_MEMBLOCK_ALIGNMENT));
    }
}

// Adds an image heap chunk (32 MiB, or bigger for one oversized image), reusing an empty table slot.
void add_chunk(uint32_t size, uint32_t need) {
    size = chunk_size_that_fits(size, need);
    // ImageAlloc retains the chunk index until its GPU retirement fence.
    // Reuse holes; never erase/move entries while any allocation can refer to
    // them. A hole is created only after every range is fence-retired.
    size_t index = 0;
    while (index < g_chunks.size() && g_chunks[index].block) ++index;
    char what[64];
    snprintf(what, sizeof what, "image heap chunk %zu", index);
    Chunk chunk{make_block(size, DkMemBlockFlags_GpuCached | DkMemBlockFlags_Image, what), size, {{0, size}}};
    if (index == g_chunks.size()) g_chunks.push_back(std::move(chunk));
    else g_chunks[index] = std::move(chunk);
    ++g_stats.imageChunks;
}

// Returns a range to a chunk's sorted free list, merging it with free neighbours on either side.
void chunk_free(Chunk& c, uint32_t offset, uint32_t size) {
    auto it = std::lower_bound(c.free.begin(), c.free.end(), std::make_pair(offset, 0u));
    it = c.free.insert(it, {offset, size});
    if (it + 1 != c.free.end() && it->first + it->second == (it + 1)->first) {
        it->second += (it + 1)->second;
        c.free.erase(it + 1);
    }
    if (it != c.free.begin() && (it - 1)->first + (it - 1)->second == it->first) {
        (it - 1)->second += it->second;
        c.free.erase(it);
    }
}

// Destroys chunks that are entirely free, keeping one spare.
void trim_image_chunks() {
    // Retain one empty normal chunk for the next scene. Keeping all historical
    // scene peaks consumed hundreds of MiB after textures were already freed.
    bool spare = false;
    for (auto& chunk : g_chunks) {
        if (!chunk.block || chunk.free.size() != 1 || chunk.free[0].first != 0 ||
            chunk.free[0].second != chunk.size) continue;
        if (!spare && chunk.size == kImageChunkSize) { spare = true; continue; }
        destroy_block(chunk.block);
        chunk.block = nullptr;
        chunk.size = 0;
        chunk.free.clear();
        --g_stats.imageChunks;
    }
}

// a polled fence, under g_fenceMutex
bool slot_done(const Slot& s) { return !s.fenced || dkFenceWait(const_cast<DkFence*>(&s.fence), 0) == DkResult_Success; }

// Raises g_completed (the newest frame known finished) to `frame`, never lowering it.
void note_completed(uint64_t frame) {
    uint64_t c = g_completed.load(std::memory_order_relaxed);
    while (frame > c && !g_completed.compare_exchange_weak(c, frame, std::memory_order_acq_rel)) {
    }
}

}  // namespace

// COS_DK_MEMBENCH=1 ([dev]): at start-up, how fast the CPU writes the way Aurora's FIFO thread fills a
// staging slot (2 KiB blocks, as its uniforms; 40-byte runs, as merged vertices) into deko3d memory that
// is CPU-uncached (the staging slots) and CPU-cached (with and without the cache flush the GPU would
// need), and into ordinary heap memory. One log line; decides whether staging should be CPU-cached.
static void memory_bench() {
    constexpr uint32_t kSize = 8u << 20;
    const DkMemBlock unc = make_block(kSize, DkMemBlockFlags_CpuUncached | DkMemBlockFlags_GpuCached, "membench");
    const DkMemBlock cac = make_block(kSize, DkMemBlockFlags_CpuCached | DkMemBlockFlags_GpuCached, "membench");
    std::vector<uint8_t> heap(kSize);
    std::vector<uint8_t> src(4096);
    for (size_t i = 0; i < src.size(); i++) src[i] = uint8_t(i * 7);
    const auto run = [&](uint8_t* dst, uint32_t chunk) {
        const uint64_t t0 = now_ns();
        for (uint32_t off = 0; off + chunk <= kSize; off += chunk) memcpy(dst + off, src.data() + (off & 1023), chunk);
        return double(now_ns() - t0) / 1e6;
    };
    uint8_t* u = static_cast<uint8_t*>(dkMemBlockGetCpuAddr(unc));
    uint8_t* c = static_cast<uint8_t*>(dkMemBlockGetCpuAddr(cac));
    double r[2][4];
    const uint32_t chunks[2] = {2048, 40};
    for (int k = 0; k < 2; k++) {
        run(heap.data(), chunks[k]);  // warm
        r[k][0] = run(u, chunks[k]);
        r[k][1] = run(c, chunks[k]);
        const uint64_t t0 = now_ns();
        dkMemBlockFlushCpuCache(cac, 0, kSize);
        r[k][2] = double(now_ns() - t0) / 1e6;
        r[k][3] = run(heap.data(), chunks[k]);
    }
    dklog("membench: 8 MiB in 2 KiB copies: uncached %.2f ms, cached %.2f ms + flush %.2f ms, heap %.2f ms; in 40-byte "
          "copies: uncached %.2f ms, cached %.2f ms + flush %.2f ms, heap %.2f ms",
          r[0][0], r[0][1], r[0][2], r[0][3], r[1][0], r[1][1], r[1][2], r[1][3]);
    destroy_block(unc);
    destroy_block(cac);
}

void memory_init() {
    if (env_flag("COS_DK_MEMBENCH", false)) memory_bench();
    DkCmdBufMaker cm;
    dkCmdBufMakerDefaults(&cm, R.device);
    cm.cbAddMem = add_cmd_memory;
    dklog("creating the command buffer");
    log_flush();
    R.cmd = dkCmdBufCreate(&cm);
    // Marks logs from builds linked with switch/third_party/deko3d, so a log shows the fixes are in (its
    // PATCHES.md: alpha blend factor, control-memory chunk leak).
    dklog("deko3d 0.5.0 from source with SFA-NX patches 1-3 (blend alpha factor, control chunk leak)");
    char what[96];
    snprintf(what, sizeof what, "command memory ring (%u frames)", kFrames);
    g_cmdMem = make_block(kFrames * kCmdSliceSize, DkMemBlockFlags_CpuUncached | DkMemBlockFlags_GpuCached, what);
    snprintf(what, sizeof what, "stream ring (%u frames: the renderer's own per-frame data)", kFrames);
    g_stream = make_block(kFrames * kStreamSliceSize, DkMemBlockFlags_CpuUncached | DkMemBlockFlags_GpuCached, what);
    g_streamCpu = static_cast<uint8_t*>(dkMemBlockGetCpuAddr(g_stream));
    g_streamGpu = dkMemBlockGetGpuAddr(g_stream);
    g_code = make_block(kCodeSize, DkMemBlockFlags_CpuUncached | DkMemBlockFlags_GpuCached | DkMemBlockFlags_Code,
                        "shader code");
    snprintf(what, sizeof what, "descriptors (%u images, %u samplers)", kImageDescriptors, kSamplerDescriptors);
    g_descriptors = make_block(align_up((kImageDescriptors + kSamplerDescriptors) * 32, DK_MEMBLOCK_ALIGNMENT),
                               DkMemBlockFlags_CpuUncached | DkMemBlockFlags_GpuCached, what);
    std::lock_guard<std::mutex> lock(g_heapMutex);
    add_chunk(kImageChunkSize, kImageChunkSize);  // the first image heap chunk now: its size shows in the set-up cost
}

// (dk.h) Waits for the slot's previous frame, frees the memory retired in it, and resets the slot's stream
// and command memory for this frame.
void frame_begin(uint64_t frame) {
    g_slot = uint32_t(frame % kFrames);
    Slot& s = g_slots[g_slot];
    if (s.fenced) {
        // RL-NX (R2_SLOT_NO_WAIT): under Ryujinx the fence has always signalled by the time the slot comes
        // round (the GPU is trivial there), so the wait has to be skipped outright for the console's
        // GPU-behind condition to exist at all.
        static const bool noWaitAlways = getenv("R2_SLOT_NO_WAIT") != nullptr;
        if (noWaitAlways) {
            static unsigned logged = 0;
            if (logged++ < 4)
                dklog("slot: frame %llu takes slot %u without waiting for frame %llu (R2_SLOT_NO_WAIT)",
                      (unsigned long long)frame, g_slot, (unsigned long long)(frame - kFrames));
        }
        for (int waited = 0; !noWaitAlways; waited++) {
            DkResult r;
            {
                std::lock_guard<std::mutex> lock(g_fenceMutex);
                r = dkFenceWait(&s.fence, 0);
            }
            if (r != DkResult_Success) {
                // waits outside the lock (frame_done polls meanwhile): the fence is not rewritten
                // before this frame's own submit
                r = dkFenceWait(&s.fence, 2'000'000'000ll);
            }
            if (r == DkResult_Success) break;
            if (waited == 0) {
                // The GPU is stuck before the channel times out: name the operation it stopped in now,
                // in case the kickoff failure that follows never reaches the log.
                dklog("frame %llu: GPU stalled on frame %llu; GPU progress follows", (unsigned long long)frame,
                      (unsigned long long)(frame - kFrames));
                kartpad_deko_log_failure_context();
                std::fflush(stderr);
                kartpad_log_flush_sync();
            }
            dklog("frame %llu: the GPU has not finished frame %llu after %d s (result %d)%s", (unsigned long long)frame,
                  (unsigned long long)(frame - kFrames), (waited + 1) * 2, int(r),
                  dkQueueIsInErrorState(R.queue) ? "; the queue is in an error state" : "");
            if (waited >= 4) {
                // RL-NX: The GPU still owns this slot. Reuse would overwrite live commands/uploads and falsely retire resources.
                fatal("frame %llu: GPU fence for frame %llu did not finish; refusing to recycle its memory",
                      (unsigned long long)frame, (unsigned long long)(frame - kFrames));
            }
        }
        note_completed(s.frame);
    }
    {
        // The slot is this frame's from now on. Its DkFence keeps the signalled state of the frame that
        // used the slot before until the submit carrying this frame's signal rewrites it: polled now it
        // would report this frame done before the GPU has it (and, through g_completed, every frame
        // before it), and Aurora's staging slots (staging_ready) were reused while the GPU still read
        // them: whole-screen garbage whenever the GPU ran behind. fenced again in fence_submitted.
        std::lock_guard<std::mutex> lock(g_fenceMutex);
        s.fenced = false;
        s.frame = frame;
    }
    // Course transitions (R.synchronous): blocks leave the GPU address space only with the GPU idle.
    if (R.synchronous && (!s.retired.empty() || !s.retiredBlocks.empty())) dkQueueWaitIdle(R.queue);
    {
        std::lock_guard<std::mutex> lock(g_heapMutex);
        for (const ImageAlloc& a : s.retired)
            if (a.chunk >= 0) chunk_free(g_chunks[size_t(a.chunk)], a.offset, a.size);
        if (!s.retired.empty()) trim_image_chunks();
    }
    s.retired.clear();
    for (const auto& retired : s.retiredBlocks) {
        DkMemBlock b = retired.block; // RL-NX: Charge released only after destroy_block.
        g_stats.blockBytes -= dkMemBlockGetSize(b);
        destroy_block(b);
    }
    s.retiredBlocks.clear();
    // what other threads freed since the last frame: freed once this frame is done
    {
        std::lock_guard<std::mutex> lock(g_deferredMutex);
        s.retired.insert(s.retired.end(), g_deferredImages.begin(), g_deferredImages.end());
        s.retiredBlocks.insert(s.retiredBlocks.end(), g_deferredBlocks.begin(), g_deferredBlocks.end());
        g_deferredImages.clear();
        g_deferredBlocks.clear();
    }
    s.streamUsed = 0;
    // dkCmdBufClear rewinds to the start of the memory fed last (deko3d 0.5.0 keeps it), which belongs
    // to the previous frame: feed this slot's first chunk explicitly (as deko_examples' CCmdMemRing)
    dkCmdBufClear(R.cmd);
    dkCmdBufAddMemory(R.cmd, g_cmdMem, g_slot * kCmdSliceSize, kCmdChunk);
    s.cmdUsed = kCmdChunk;
    s.cmdOverflowUsed = 0;
    g_cmdFedThisFrame = kCmdChunk;
    g_inFrame = true;
}

// Records the slot's fence at the end of the frame; it counts once the list holding it is submitted.
void frame_end() {
    Slot& s = g_slots[g_slot];
    dkCmdBufSignalFence(R.cmd, &s.fence, true);
    g_fencePending = true;  // the fence counts once the list with the signal is submitted
    g_inFrame = false;
    g_stats.frames++;
    g_stats.cmdBytesSum += g_cmdFedThisFrame;
    g_stats.cmdBytesMax = std::max(g_stats.cmdBytesMax, g_cmdFedThisFrame);
    g_stats.streamBytesMax = std::max<uint64_t>(g_stats.streamBytesMax, s.streamUsed);
}

// device.cpp's submit holds the same lock while the queue writes the fences
std::mutex& fence_mutex() { return g_fenceMutex; }

// under fence_mutex, right after a submit of the frame's command buffer: the frame's fence was in it
void fence_submitted() {
    if (g_fencePending) {
        g_slots[g_slot].fenced = true;
        g_fencePending = false;
    }
}

// True when the given frame's fence has signalled (polled, never waits).
bool frame_done(uint64_t frame) {
    if (frame == 0 || frame <= g_completed.load(std::memory_order_acquire)) return true;
    Slot& s = g_slots[frame % kFrames];
    std::lock_guard<std::mutex> lock(g_fenceMutex);
    if (s.frame != frame) return s.frame > frame;  // reused: waited for in frame_begin
    if (s.fenced && slot_done(s)) {
        note_completed(frame);
        return true;
    }
    return false;
}

// RL-NX (Stage152): Idle epoch & bounded frame wait for fence-free Allocation retirement.
static std::atomic<uint64_t> g_idleEpoch{0};
uint64_t idle_epoch() { return g_idleEpoch.load(std::memory_order_acquire); }
void bump_idle_epoch() { g_idleEpoch.fetch_add(1, std::memory_order_release); }

bool frame_wait(uint64_t frame, uint64_t timeoutNs) {
    if (frame_done(frame)) return true;
    DkFence fenceCopy{};
    {
        std::lock_guard<std::mutex> lock(g_fenceMutex);
        Slot& s = g_slots[frame % kFrames];
        if (s.frame != frame) return s.frame > frame;
        if (!s.fenced) return false;
        fenceCopy = s.fence;
    }
    if (dkFenceWait(&fenceCopy, timeoutNs) == DkResult_Success) {
        note_completed(frame);
        return true;
    }
    return false;
}

// Bump allocation from this frame's stream slice; reset at frame_begin when the slot comes round again.
StreamAlloc stream_alloc(uint32_t size, uint32_t alignment) {
    Slot& s = g_slots[g_slot];
    const uint32_t offset = align_up(s.streamUsed, std::max<uint32_t>(alignment, 4));
    if (!g_inFrame || offset + size > kStreamSliceSize) {
        static int logged = 0;
        if (logged++ < 20)
            dklog("stream: %u bytes do not fit in frame %llu's %u MiB slice (%u used)%s", size,
                  (unsigned long long)R.frame + 1, kStreamSliceSize >> 20, s.streamUsed,
                  g_inFrame ? "" : " (outside a frame)");
        g_stats.streamFull++;
        return {};
    }
    s.streamUsed = offset + size;
    const uint32_t at = g_slot * kStreamSliceSize + offset;
    return {g_streamCpu + at, g_streamGpu + at};
}

// (dk.h) Repeats deko3d's tile-height choice and its level-0 shrink; when they disagree, the shrunk tile
// is set explicitly so every mip level is laid out with the same tile height.
void image_tile_size_fix(DkImageLayoutMaker& m, uint32_t rows) {
    if (m.flags & (DkImageFlags_PitchLinear | DkImageFlags_CustomTileSize | DkImageFlags_UsageVideo)) return;
    if (m.type == DkImageType_1D || m.type == DkImageType_1DArray || m.type == DkImageType_3D ||
        m.type == DkImageType_Buffer)
        return;  // (3D images: deko3d's depth tile never shrinks at level 0)
    if (m.type == DkImageType_2DMS || m.type == DkImageType_2DMSArray) {
        if (m.msMode == DkMsMode_4x || m.msMode == DkMsMode_8x) rows *= 2;  // the multisampled height
    }
    // deko3d's choice (dkImageLayoutInitialize: pickTileSize of 1.5 x the height in GOBs) ...
    const uint32_t gobs = (rows + rows / 2 + 7) / 8;
    const uint32_t tile = gobs >= 16 ? 4 : gobs >= 8 ? 3 : gobs >= 4 ? 2 : gobs >= 2 ? 1 : 0;
    // ... and its level-0 shrink (calcLevelOffset: adjustTileSize(m_tileH, 8, height))
    uint32_t shrunk = tile;
    while (shrunk && (8u << (shrunk - 1)) >= rows) shrunk--;
    if (shrunk == tile) return;  // deko3d's own layout is consistent
    m.flags |= DkImageFlags_CustomTileSize;
    m.tileSize = DkTileSize(shrunk);
}

// First fit over all chunks' free lists; if nothing fits, a new chunk is added and the search repeated.
ImageAlloc image_alloc(uint32_t size, uint32_t alignment) {
    size = align_up(size, 256);
    alignment = std::max<uint32_t>(alignment, 256);
    std::lock_guard<std::mutex> lock(g_heapMutex);
    for (int pass = 0; pass < 2; pass++) {
        for (size_t ci = 0; ci < g_chunks.size(); ci++) {
            Chunk& c = g_chunks[ci];
            for (size_t i = 0; i < c.free.size(); i++) {
                auto [off, len] = c.free[i];
                const uint32_t at = align_up(off, alignment);
                if (at - off + size > len) continue;
                c.free.erase(c.free.begin() + long(i));
                if (at > off) chunk_free(c, off, at - off);
                if (at + size < off + len) chunk_free(c, at + size, off + len - at - size);
                g_stats.imageBytes += size;
                return {c.block, at, size, int(ci)};
            }
        }
        const uint32_t need = align_up(size + alignment, DK_MEMBLOCK_ALIGNMENT);
        add_chunk(std::max(kImageChunkSize, need), need);
    }
    fatal("image heap: cannot place %u bytes", size);
}

// RL-NX (Stage171): FIFO thread, once a frame: 1 if a whole chunk did not fit since the last call.
extern "C" int rl_heap_reserve_arm(void) __attribute__((weak));   // RL-NX (Stage177): malloc_switch_new.cpp
extern "C" int rl_heap_reserve_taken(void) __attribute__((weak));
extern "C" int rlnxTakeLowImageMemory() {
    if (rl_heap_reserve_arm) { // RL-NX (Stage177)
        static unsigned wait = 0; // frames until the next try to take the reserve (again)
        if (rl_heap_reserve_taken()) {
            dklog("heap full: the memory kept back was used; dropping cached textures");
            g_lowImageMemory.store(1, std::memory_order_relaxed);
            wait = 300;
        } else if (wait) --wait;
        else { rl_heap_reserve_arm(); wait = 60; }
    }
    return g_lowImageMemory.load(std::memory_order_relaxed) ? g_lowImageMemory.exchange(0) : 0;
}

// Render worker: frees image memory once the current frame's slot comes round again (its GPU work done).
void image_free_later(const ImageAlloc& a) {
    if (a.chunk < 0) return;
    {
        std::lock_guard<std::mutex> lock(g_heapMutex);
        g_stats.imageBytes -= a.size;
    }
    g_slots[g_slot].retired.push_back(a);
}

// Any thread: hands the free to the render worker's next frame (then freed like image_free_later).
void image_free_deferred(const ImageAlloc& a) {
    if (a.chunk < 0) return;
    {
        std::lock_guard<std::mutex> lock(g_heapMutex);
        g_stats.imageBytes -= a.size;
    }
    std::lock_guard<std::mutex> lock(g_deferredMutex);
    g_deferredImages.push_back(a);
}

// A memory block of its own, CPU-writable (uncached) and GPU-cached.
Block block_create(uint32_t size, const char* what) {
    size = align_up(std::max<uint32_t>(size, 1), DK_MEMBLOCK_ALIGNMENT);
    Block b;
    b.block = make_block(size, DkMemBlockFlags_CpuUncached | DkMemBlockFlags_GpuCached, what);
    b.cpu = static_cast<uint8_t*>(dkMemBlockGetCpuAddr(b.block));
    b.gpu = dkMemBlockGetGpuAddr(b.block);
    b.size = size;
    std::lock_guard<std::mutex> lock(g_heapMutex);
    g_stats.blockBytes += size;
    return b;
}

// Destroys the block once the GPU is past the frame that may still use it.
void block_free_deferred(DkMemBlock b, std::shared_ptr<const void> lifetime) {
    if (!b) return;
    std::lock_guard<std::mutex> lock(g_deferredMutex);
    g_deferredBlocks.push_back({b, std::move(lifetime)}); // RL-NX:
}

// COS_DK_SHADER_SCHED (diagnostic, SwitchWakerHD's grass-speck bisection, bisect.cpp at 936f415): uam's Maxwell
// scheduling words patched in every DKSH as it is loaded. 0 as compiled (default); 1 no dual issue (uam patch 7
// already compiles none); 2 = 1 + every instruction waits on all six scoreboards (no read of a TEX/IPA/MUFU result
// before it lands); 3 = 2 + stall 15 (slow). Logged by sched_report.
struct DkshHeader {
    uint32_t magic, header_sz, control_sz, code_sz, programs_off, num_programs;
};
struct DkshProgram {
    uint32_t type, entrypoint, num_gprs, constbuf1_off, constbuf1_sz, per_warp_scratch_sz;
};
constexpr uint32_t kDkshMagic = 0x48534B44;
constexpr uint32_t kSphSize = 0x50;  // the shader program header in front of a graphics program's code
static uint64_t g_schedModules = 0, g_schedWords = 0;

// The COS_DK_SHADER_SCHED mode, read once (0 = leave uam's scheduling alone, the normal case).
static int shader_sched() {
    static const int v = int(std::clamp(env_long("COS_DK_SHADER_SCHED", 0), 0L, 3L));
    return v;
}

// Rewrites the Maxwell scheduling control words of one loaded DKSH according to the mode (see above).
static void sched_patch(uint8_t* p, uint32_t size) {
    const int mode = shader_sched();
    if (mode == 0 || size < sizeof(DkshHeader)) return;
    DkshHeader h;
    memcpy(&h, p, sizeof h);
    if (h.magic != kDkshMagic || h.num_programs != 1 || h.programs_off + sizeof(DkshProgram) > h.control_sz ||
        uint64_t(h.control_sz) + h.code_sz > size)
        return;
    DkshProgram prog;
    memcpy(&prog, p + h.programs_off, sizeof prog);
    if (prog.type == 5) return;  // compute
    uint8_t* code = p + h.control_sz;
    const uint32_t start = prog.entrypoint + kSphSize;
    const uint32_t end = prog.constbuf1_sz ? prog.constbuf1_off : h.code_sz;
    if (start % 32 || end > h.code_sz || start >= end) return;
    g_schedModules++;
    // one control qword per group of three instructions, 21 bits each
    for (uint32_t at = start; at + 32 <= end; at += 32) {
        uint64_t ctl;
        memcpy(&ctl, code + at, 8);
        uint64_t out = ctl;
        for (int i = 0; i < 3; i++) {
            uint64_t f = (ctl >> (21 * i)) & 0x1FFFFF;
            if ((f & 15) == 0) f |= 1;                            // stall 0 = dual issue: stall 1 instead
            if (mode >= 2) f |= uint64_t(0x3F) << 11;             // wait on every scoreboard
            if (mode >= 3) f |= 15;
            out = (out & ~(uint64_t(0x1FFFFF) << (21 * i))) | (f << (21 * i));
        }
        if (out != ctl) {
            memcpy(code + at, &out, 8);
            g_schedWords++;
        }
    }
}

// One log line saying which scheduling mode ran and how much it patched.
void sched_report() {
    static const char* const kSched[] = {"as compiled by uam", "no dual issue",
                                         "no dual issue + every instruction waits on all scoreboards",
                                         "no dual issue + all scoreboards + stall 15 (slow)"};
    dklog("shader scheduling: COS_DK_SHADER_SCHED=%d (%s); %llu modules patched, %llu control words changed",
          shader_sched(), kSched[shader_sched()], (unsigned long long)g_schedModules, (unsigned long long)g_schedWords);
}

static std::atomic<bool> g_codeWritten{false};

// RL-NX (Stage125): Relaxed load fast path eliminates atomic ldaxr/stlxr exchange on every draw when no new shader loaded.
bool code_take_written() {
    if (!g_codeWritten.load(std::memory_order_relaxed)) [[likely]] return false;
    return g_codeWritten.exchange(false, std::memory_order_acq_rel);
}

// Before draws that may use newly loaded shaders: invalidates the GPU caches that could still hold stale
// bytes of the code block (only when code_load wrote something since the last call).
void code_make_visible() {
    if (!code_take_written()) return;
    // The code block is CPU-uncached and GPU-cached: the CPU's bytes are in memory, but the GPU's L2
    // can still hold what was there before (the GPU prefetches past the last shader's end, into where
    // the next one is written). L2 first, then the shader caches that refill from it, as deko3d's
    // own post-flush invalidation does between dkQueueFlush calls.
    dkCmdBufBarrier(R.cmd, DkBarrier_None, DkInvalidateFlags_L2Cache);
    dkCmdBufBarrier(R.cmd, DkBarrier_None, DkInvalidateFlags_Shader);
}

// (dk.h) Appends DKSH to the code block (never freed: shaders live for the whole session) and initialises it.
bool code_load(DkShader& shader, const void* dksh, uint32_t size, const char* name) {
    std::lock_guard<std::mutex> lock(g_codeMutex);
    const uint32_t at = align_up(g_codeUsed, DK_SHADER_CODE_ALIGNMENT);
    if (at + size > kCodeSize - DK_SHADER_CODE_UNUSABLE_SIZE) {
        static int logged = 0;
        if (logged++ < 10) dklog("shader code memory full: %s (%u bytes) not loaded", name, size);
        return false;
    }
    uint8_t* const dst = static_cast<uint8_t*>(dkMemBlockGetCpuAddr(g_code)) + at;
    memcpy(dst, dksh, size);
    sched_patch(dst, size);
    DkShaderMaker m;
    dkShaderMakerDefaults(&m, g_code, at);
    dkShaderInitialize(&shader, &m);
    if (!dkShaderIsValid(&shader)) {
        dklog("shader %s (%u bytes of DKSH) is not valid", name, size);
        return false;
    }
    g_codeUsed = at + size;
    g_stats.codeBytes = g_codeUsed;
    g_codeWritten.store(true, std::memory_order_release);
    return true;
}

// Bytes of the code block in use.
uint32_t code_used() {
    std::lock_guard<std::mutex> lock(g_codeMutex);
    return g_codeUsed;
}

DkGpuAddr image_descriptors() { return dkMemBlockGetGpuAddr(g_descriptors); }
DkGpuAddr sampler_descriptors() { return dkMemBlockGetGpuAddr(g_descriptors) + kImageDescriptors * 32; }

// Statistics for the 30-second summary; the per-period maxima reset with each call.
MemoryStats memory_stats_take() {
    MemoryStats s;
    {
        std::lock_guard<std::mutex> lock(g_heapMutex);
        s = g_stats;
    }
    {
        std::lock_guard<std::mutex> lock(g_codeMutex);
        s.codeBytes = g_codeUsed;
    }
    g_stats.cmdBytesMax = g_stats.cmdBytesSum = g_stats.cmdOverflows = 0;
    g_stats.streamBytesMax = g_stats.streamFull = g_stats.frames = 0;
    return s;
}

// (dk.h) Restart only, after aurora_shutdown with the GPU idle: destroys the command buffer and every
// memory block still alive (rings, code, descriptors, image heap chunks, staging, retired ones), so the
// heap is free of GPU locks when hbloader loads the next NRO. Nothing may render afterwards; the
// bookkeeping that points at the blocks is cleared so no later call destroys one twice.
uint32_t memory_release_all() {
    if (R.cmd != nullptr) {
        dkCmdBufDestroy(R.cmd);
        R.cmd = nullptr;
    }
    std::vector<DkMemBlock> blocks;
    {
        std::lock_guard<std::mutex> lock(g_liveBlocksMutex);
        blocks.swap(g_liveBlocks);
    }
    for (DkMemBlock b : blocks) dkMemBlockDestroy(b);
    for (Slot& s : g_slots) {
        s.cmdOverflow.clear();
        s.retired.clear();
        s.retiredBlocks.clear();
    }
    {
        std::lock_guard<std::mutex> lock(g_deferredMutex);
        g_deferredBlocks.clear();
    }
    {
        std::lock_guard<std::mutex> lock(g_heapMutex);
        g_chunks.clear();
    }
    g_stream = g_cmdMem = g_code = g_descriptors = nullptr;
    g_streamCpu = nullptr;
    return uint32_t(blocks.size());
}

}  // namespace swdk
