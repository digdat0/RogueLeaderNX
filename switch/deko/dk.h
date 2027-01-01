// This Source Code Form is subject to the terms of the Mozilla Public License, v. 2.0. If a copy of
// the MPL was not distributed with this file, You can obtain one at https://mozilla.org/MPL/2.0/.
// Adapted from SwitchWakerHD (https://github.com/centollOS/SwitchWakerHD) at df8fbde:
// runtime/src/gfx/deko/dk.h.
#pragma once
// The deko3d renderer of the Switch NRO: one device, one
// graphics queue, one command buffer that only Aurora's render worker records into, per-frame rings
// with a fence per frame, the image heap, the shader code block and the descriptor sets. Namespace
// swdk, as switch/deko's shader files. switch/deko/aurora (compiled into Aurora) records Aurora's
// frames with it.
//
// Device conventions (plan section 3.1): DkDeviceFlags_OriginUpperLeft | DkDeviceFlags_DepthZeroToOne:
// window and image row 0 at the top, clip-space z from 0 to 1, clip-space y up (deko3d 0.5.0's
// viewport transform has scaleY = -height/2 with this origin, so normalized y = +1 is row 0;
// SwitchWakerHD dk.h:6-10). That is WebGPU's clip space, so Aurora's WGSL keeps its y through Tint
// (dawn-switch-tint-position-y-up.patch); COS_DK_TEST_PATTERN=1 shows all of it in one picture, and
// the Conventions switches below turn each part around without a rebuild if the console says
// otherwise.
#include <deko3d.h>

#include <atomic>
#include <cstdarg>
#include <cstdint>
#include <mutex>
#include <memory> // RL-NX: Resource accounting survives deferred native frees.
#include <string>
#include <vector>

#include "shader_translate.h"  // SlotBinding: what each WGSL binding of a fixed shader became

// RL-NX: switch/src/menu_switch.cpp - the - menu's panel and frame rate counter, drawn over the
// presented picture (the 3x5 text pass above).
// RL-NX: true if it recorded anything (only while the panel is open)
extern "C" bool rl_nx_menu_draw();
extern "C" void rl_nx_boot_draw(float fraction, const char* detail, const char* hint);  // RL-NX (Stage204): the loading screen (menu_switch.cpp)
extern "C" void rl_nx_boot_end();                                                      // the game draws now: gives the memory back
extern "C" void rl_nx_fps_draw(int fps);  // RL-NX (Stage203): the FPS counter in the game's font (menu_switch.cpp)

namespace swdk {

// ---- memory (memory.cpp) -------------------------------------------------------------------------
// Per-frame resources come in kFrames slots; a slot is reused after its fence (the frame kFrames
// earlier) has signalled. Aurora's own frame data (vertices, uniforms, indices, storage, texture
// uploads: 63 MiB per frame) lives in its staging blocks (staging_block_create), which the FIFO
// thread writes and the GPU reads in place; the stream slice holds the renderer's own per-frame data
// (the immediates block, the present's uniforms).
constexpr uint32_t kFrames = 3;
constexpr uint32_t kStreamSliceSize = 8u << 20;    // per frame: the renderer's own data
constexpr uint32_t kCmdSliceSize = 4u << 20;       // per frame: command memory
constexpr uint32_t kCmdChunk = 64u << 10;          // fed at frame_begin, then as the command buffer asks
constexpr uint32_t kImageChunkSize = 32u << 20;    // bound unused space retained across scenes
constexpr uint32_t kCodeSize = 64u << 20;          // RL-NX (Stage157): 64 MiB shader code (DKSH), bump allocated, never freed
constexpr uint32_t kImageDescriptors = 8192, kSamplerDescriptors = 1024;
constexpr uint32_t kQueueCommandMemory = 1u << 20; // the queue's own command memory
// Thread priorities: 0x3B at most. SwitchWakerHD's first deko3d NRO died at start on a thread created
// with 0x3C, which the NPDM refuses (SwitchWakerHD shaders_dk.cpp:77-79); the uam worker uses this.
constexpr int kMaxThreadPriority = 0x3B;
constexpr int kBoostThreadPriority = 0x2C;  // the game thread's: the uam worker during the boot preload

struct StreamAlloc {
    void* cpu = nullptr;
    DkGpuAddr gpu = 0;
    explicit operator bool() const { return cpu != nullptr; }
};
// a suballocation of the image heap
struct ImageAlloc {
    DkMemBlock block = nullptr;
    uint32_t offset = 0, size = 0;
    int chunk = -1;
};
// a memory block of its own, CPU-uncached and GPU-cached (Aurora's staging, oversized uploads)
struct Block {
    DkMemBlock block = nullptr;
    uint8_t* cpu = nullptr;
    DkGpuAddr gpu = 0;
    uint32_t size = 0;
    explicit operator bool() const { return block != nullptr; }
};

void memory_init();
void present_shaders_preload(); // RL-NX (Stage157): Preload presentation DKSH before shader caches.
uint32_t memory_release_all();  // Restart: destroys the command buffer and every memory block; returns the block count
void frame_begin(uint64_t frame);   // waits for the slot's fence, resets its stream and command memory
void frame_end();                   // the fence after this frame's commands (recorded into the command buffer)
bool frame_done(uint64_t frame);    // the GPU has finished that frame's commands (no wait; render worker)
bool frame_wait(uint64_t frame, uint64_t timeoutNs); // RL-NX (Stage152): bounded wait for frame fence (prepare_map)
uint64_t idle_epoch();              // RL-NX (Stage152): incremented on dkQueueWaitIdle for Allocation retirement
void bump_idle_epoch();             // RL-NX (Stage152): call after dkQueueWaitIdle(R.queue)
// held while the queue writes the fences (every submit) and while they are polled
std::mutex& fence_mutex();
void fence_submitted();  // under fence_mutex after submitting the frame command buffer (memory.cpp)
StreamAlloc stream_alloc(uint32_t size, uint32_t alignment);  // this frame's slice; empty when full (logged)
// Thread-safe: the FIFO thread creates Aurora's textures
ImageAlloc image_alloc(uint32_t size, uint32_t alignment);
// Before dkImageLayoutInitialize of a block-linear 2D image whose level 0 is `rows` rows tall
// (compressed: rows of blocks): deko3d 0.5.0 picks a tile its level-0 layout then shrinks, so 6-8-row
// images (BC 24x24..32x32) overlap their next level unless the tile is set explicitly (SwitchWakerHD
// memory.cpp; the HD packs' BC textures need it, every image goes through it).
void image_tile_size_fix(DkImageLayoutMaker& m, uint32_t rows);
void image_free_later(const ImageAlloc& a);  // render worker: freed when the GPU is done with the current frame
// Any thread: freed once the render worker's next frame has started and the GPU has finished it
void image_free_deferred(const ImageAlloc& a);
// Any thread (logged; null when the heap is exhausted)
Block block_create(uint32_t size, const char* what);
void block_free_deferred(DkMemBlock b, std::shared_ptr<const void> lifetime = {}); // RL-NX:  // any thread: destroyed as image_free_deferred frees
// Copies DKSH into the code block and initializes the shader; false (logged) if full or invalid.
// Thread-safe.
bool code_load(DkShader& shader, const void* dksh, uint32_t size, const char* name);
// whether code_load wrote code since the last call (render worker: then the GPU's shader caches are invalidated
// before the next shader bind, so they cannot keep stale lines of the new code's addresses, e.g. prefetched)
bool code_take_written();
// render worker, before binding shaders: code written since the last call is made visible to the GPU
void code_make_visible();
// the "[dk] shader scheduling:" line: COS_DK_SHADER_SCHED (diagnostic, memory.cpp) and what it patched
void sched_report();
uint32_t code_used();
DkGpuAddr image_descriptors();
DkGpuAddr sampler_descriptors();
struct MemoryStats {
    uint64_t cmdBytesMax = 0, cmdBytesSum = 0;  // command memory fed per frame (64 KB steps)
    uint64_t cmdOverflows = 0;                  // frames that needed more than kCmdSliceSize
    uint64_t streamBytesMax = 0, streamFull = 0;
    uint64_t frames = 0;
    uint64_t imageBytes = 0, imageChunks = 0, codeBytes = 0, blockBytes = 0;
};
MemoryStats memory_stats_take();  // per-frame figures since the last call; totals as they are

// ---- descriptors (descriptors.cpp) -----------------------------------------------------------------
// Image slots below kReservedImages and sampler slots below kReservedSamplers belong to the
// renderer's own passes; the rest are handed out (Aurora's texture views and samplers) and come back
// once the GPU has finished the frame that freed them. Writes are commands (dkCmdBufPushData),
// ordered with the draws. Render worker only.
constexpr uint32_t kPatternImage = 64;                           // the test pattern's texture
constexpr uint32_t kEmptyImage = 65;                             // a 1x1 black texture (missing views)
constexpr uint32_t kReservedImages = 128;
enum : uint32_t { kSamplerLinearClamp = 0, kSamplerNearestClamp = 1, kReservedSamplers = 16 };
void descriptors_frame_start();  // binds the sets; writes the reserved samplers once; retires slots
void write_image_descriptor(uint32_t slot, const DkImage& image);
void write_image_view_descriptor(uint32_t slot, const DkImageView& view);
uint32_t image_slot_alloc();      // a free slot at or above kReservedImages; 0 when none (logged)
void image_slot_free(uint32_t slot);
// A sampler slot for this sampler (key: a hash of it), written now if new; slots are kept by key and
// the least recently used one is reused when all are taken (kSamplerNearestClamp if none can be).
uint32_t sampler_slot(const DkSampler& sampler, uint64_t key);
uint64_t sampler_eviction_epoch(); // RL-NX (Stage135): Epoch bumped only on sampler eviction, for Samp::cachedSlot.
struct DescriptorStats {
    uint64_t imageWrites = 0, samplerWrites = 0, samplerEvictions = 0;
    uint32_t imagesUsed = 0, samplersUsed = 0;
};
DescriptorStats descriptor_stats();

// ---- the device (device.cpp) ---------------------------------------------------------------------
struct Renderer {
    DkDevice device = nullptr;
    DkQueue queue = nullptr;
    DkCmdBuf cmd = nullptr;  // the render worker's command buffer (one list per frame, or more: submit)
    uint64_t frame = 0;      // frames presented
    uint32_t width = 1280, height = 720;  // the swapchain images (the window)
    bool zcull = false;      // COS_DK_ZCULL=1 (queue flag; off by default, plan section 7.5)
    bool frameOpen = false;  // between frame_open and the present
    // course transitions (switch/src/transition_guard.cpp): every GPU operation completes before the
    // next is recorded, and frame_begin unmaps memory only with the GPU idle (backend_commands.cpp)
    bool synchronous = false;
};
extern Renderer R;

// The conventions the test pattern checks, each switchable from the environment (env_flag) so
// that the first console session can correct them without a rebuild; all logged at start
// ("[dk] conventions:"). The defaults are the plan's: WebGPU's clip space and facing as they are.
struct Conventions {
    bool flipY = false;        // COS_DK_FLIP_Y=1: every game pass drawn with clip-space y negated
                               // (a viewport swizzle; the winding on screen flips with it)
    bool flipFront = false;    // COS_DK_FLIP_FRONT=1: Aurora's front face inverted (CW <-> CCW)
    bool flipTexture = false;  // COS_DK_FLIP_TEXTURE=1: texture uploads written bottom row first
    bool flipPresent = false;  // COS_DK_FLIP_PRESENT=1: the picture shown upside down at the present
};
extern Conventions C;

// The frame's commands: frame_open (render worker, at Aurora's frame start) waits for the slot and
// binds the descriptor sets; submit sends what is recorded so far (the frame
// goes on in the same slot); frame_present ends it.
void frame_open();
// RL-NX (Stage131): Optional flush=false defers dkQueueFlush when frame_present follows immediately.
void submit(const char* why, bool flush = true);
void flush_if_unflushed();
// A CPU wait/poll must not depend on a future presentation flushing the queue.
void submit_readback(const char* why);
// the game's picture (Aurora's present, switch/deko/aurora), or null: called with stage 0 before the
// swapchain image is bound (offscreen passes: the resample), then with stage 1 into the bound image,
// and with stage 2 at the end of the present pass
using PictureFn = void (*)(void* user, int stage);
// A swapchain image the presenter acquired before taking the renderer's lock (present_acquire). The
// window's dequeue blocks until the display gives an image back; holding the lock meanwhile stalled
// every other thread's renderer work. Only the presenter uses the swapchain.
struct PresentImage {
    int slot = -1;
    DkFence fence{};
    uint64_t acquireNs = 0;
};
// False when the window must be resized first: frame_present then acquires under the lock as before.
bool present_acquire(PresentImage* image);
// fullWindow: the picture covers the whole window with one draw that needs no depth (the game's present),
// so the window's colour and depth clears are skipped.
void frame_present(PictureFn picture, void* user, const PresentImage* acquired = nullptr, bool fullWindow = false);
// Opt-in, bounded GPU readbacks for black-frame diagnosis. Enabled by the file
// sdmc:/switch/SFA-NX/deko-capture.flag; inactive during normal runs.
bool capture_frame();
void capture_image(const DkImageView& view, uint32_t width, uint32_t height,
                   DkImageFormat format, const char* label);
struct SubmitStats {
    uint64_t submits = 0, frames = 0, entryFlushes = 0, fenceBatches = 0;
};
SubmitStats submit_stats();
// After recording commands that end GPFIFO entries (a full barrier ends two, a flushing fence signal one or
// two). deko3d kicks off a list's entries only at a queue flush, and a map load recording hundreds of uploads
// in one frame made a list libnx refused to kick off (1479 entries, 2345-0002): at 128 the list is submitted
// and the queue flushed.
void gpfifo_entries_recorded(uint32_t entries);

// ---- the renderer's own shaders, embedded DKSH compiled by uam at build time (shaders/*.glsl)
enum ShaderId { kTextVs, kTextFs, kShaderCount };
const DkShader* builtin_shader(ShaderId id);  // null if it did not load (logged)

// Viewport and scissor over a window rectangle (pixels from the top left).
void set_view(uint32_t x, uint32_t y, uint32_t w, uint32_t h);
// Rasterizer (no culling), blend (straight alpha) and depth state for the renderer's 2D passes.
void bind_2d_state(bool blend);

// ---- shaders (shaders.cpp, shader_cache.cpp) ---------------------------------------------------------
// Every DKSH the renderer can draw with, by (stage, XXH3 of the GLSL uam compiled): the offline
// cache (initial_dksh_cache.bin next to the NRO, built from the pipeline database), this console's
// own (native/user/cache/dksh_local.bin, what the uam worker compiled for the pipelines the offline
// cache lacked) and the misses compiled during the session. Plan section 6.
void shader_cache_init(uint32_t gxConfigVersion);
// A fixed shader of the file's named records (e.g. "dk_test_pattern.vs_main") with its slots; null
// when absent.
struct ShaderEntry;
struct NamedShader {
    DkShader shader;
    std::vector<SlotBinding> bindings;
    ShaderEntry* entry = nullptr;  // its registry entry (Ready)
};
const NamedShader* shader_cache_named(const char* name);
const char* shader_cache_status();  // a short line for the test pattern's legend
void shader_cache_add_names(const struct DkshFile& file);
// A newly translated stage: its record goes to dksh_local.bin and the session journal now, and its
// WGSL to Cache/deko/sources (training input for the seeds).
void shader_record_stage(const std::string& key, ShaderStage stage, uint64_t hash,
                         const std::vector<SlotBinding>& slots, const std::string& source);
// A stage found in a loaded cache file: only the session journal records it, batched with the
// use counts (no SD-card access on the pipeline build).
void shader_note_stage(const std::string& key, ShaderStage stage, uint64_t hash,
                       const std::vector<SlotBinding>& slots);

// One stage's shader. state: Missing (no GLSL yet), Queued / Compiling (the uam worker has it),
// Compiled (DKSH waiting for the render worker's load budget), Ready (loaded: `shader` is valid),
// Failed (uam refused it; the draws that need it stay skipped).
enum class ShaderState : uint8_t { Missing, Queued, Compiled, Ready, Failed };
struct ShaderEntry {
    ShaderStage stage = ShaderStage::Vertex;
    uint64_t glslHash = 0;
    std::atomic<ShaderState> state{ShaderState::Missing};
    std::atomic<uint32_t> skippedDraws{0};  // draws skipped waiting for it (the worker's queue order)
    std::atomic<uint64_t> usedDraws{0}; // render-thread increments; compiler worker saves snapshots
    DkShader shader{};
    std::vector<uint8_t> dksh;  // Compiled: the uam output until it is loaded
    // Named stage records waiting for this entry's compile (g_jobMutex): written by the uam worker
    // once it succeeds, so dksh_local.bin never names a stage whose shader failed.
    struct PendingRecord { std::string key; std::vector<SlotBinding> slots; std::string source; };
    std::vector<PendingRecord> pendingRecords;
};
// The entry of a stage's GLSL hash, created (Missing) if new. Stable pointers, never freed.
ShaderEntry* shader_entry(ShaderStage stage, uint64_t glslHash);
// Queues a Missing entry's GLSL on the uam worker (any thread; foreground first). True if queued now.
bool shader_compile(ShaderEntry* e, const std::string& glsl, bool foreground);
// Blocks until the entry is Compiled, Ready or Failed (the compile thread's wait for its pipelines,
// which keeps Aurora's warm-up and loading screen measuring real build times). False if Failed.
bool shader_wait(ShaderEntry* e);
// shader_record_stage once the entry compiles (now if it already has; never if it failed).
void shader_record_stage_when_compiled(ShaderEntry* e, const std::string& key, ShaderStage stage,
                                       const std::vector<SlotBinding>& slots, const std::string& source);
// Render worker: the entry is drawable now; a Compiled one is loaded if this frame's budget
// (COS_DK_SHADER_BUDGET, default 64; 0 = no limit) allows. Counts a skipped draw otherwise.
bool shader_usable(ShaderEntry* e);
void shaders_frame_start();  // the budget's frame (render worker)
// The uam worker at kBoostThreadPriority (true) or back at kMaxThreadPriority.
void shader_compile_boost(bool on);
// Starts the uam worker and reads dksh_local.bin (after shader_cache_init).
void shaders_init(uint32_t gxConfigVersion);
void shaders_shutdown();  // ends the uam worker thread (at exit)

// ---- RL-NX: one line per presented frame (R2_DEKO_FRAME_LOG=1) -------------------------------------
// What the deko3d side did with a frame, as opposed to what the bridge recorded: the passes the replay
// began, the draws it issued, the draws it skipped for a shader that was not loaded, how the frame's
// commands were cut into submits and where the last cut fell, and the bytes copied into the XFB. The
// bridge's own counters ("display copy ... M draws in the frame") say what was recorded; these say what
// came out of the Aurora -> deko3d conversion. See docs/PERF_HANDOFF.md 9.27.
void diag_frame_begin();   // frame_open: reset the counters
void diag_pass_begin();    // begin_pass_native, once the pass's targets and clears are recorded
// end_pass_native: the pass's label, how many draws it replayed, and its target's label - so a frame's line
// says which pass drew the frame and whether it drew into the texture the picture is taken from.
void diag_pass_end(const char* label, const char* target, uint64_t draws);
// kd::draw: false when bind_pipeline skipped it for a missing shader, else target 0's blend mode as a tag
// ((op << 12) | (src << 6) | dst of the deko3d factors; 0 = blending off) and the depth test enable. The tag is
// what separates an ordinary alpha blend from the subtract-with-zero-alpha mode that paints nothing, so a pass
// whose draws change mode between frames is visible in the frame line.
void diag_draw(bool issued, unsigned blendTag, bool depthTest, unsigned compareOp);
bool diag_draw_active(); // RL-NX (Stage152): true if R2_DEKO_FRAME_LOG / R2_CAPTURE_ON_BREAK / R2_CAPTURE_FLICKER is set
// Bytes of one texture-to-texture copy; `label` is the destination's, so the XFB's share is separable, and
// `source` is the image it read - the target the frame's picture actually came from.
void diag_copy_bytes(uint32_t bytes, const char* label, const char* source);
// A submit of what is recorded so far; `why` names the call site, null for the frame's own final submit.
void diag_split(const char* why);
// RL-NX (R2_DEPTH_SHOT=1): copies a pass's depth target into a per-frame ring, so a frame the break
// trigger calls broken can be written with its depth beside it - whether the world wrote depth at all.
// RL-NX: `floatDepth` says whether the target holds 32-bit floats (the EFB's depth does - Aurora's
// Depth32Float, DkImageFormat_ZF32) or a 24-bit integer (Z24X8/Z24S8). Without it the readback decoded byte 2
// of a float as if it were a Z24 top byte, which turned 1.0f into "0x80 = 0.502" (9.30).
void depth_shot_pass(const DkImageView& depth, uint32_t width, uint32_t height, uint64_t draws, bool floatDepth);
void diag_frame_report();  // frame_present, after the present

// ---- the test pattern (pattern.cpp), COS_DK_TEST_PATTERN=1 ------------------------------------------
bool pattern_enabled();
void pattern_init();  // its texture (render worker, inside a frame)
void pattern_draw();  // into the bound swapchain image and depth buffer
// 3x5 pixel text at (left, top) window pixels, `scale` pixels per font pixel (the pattern's legend)
void draw_text(int left, int top, int scale, const char* const* lines, int count, const float fg[4],
               const float bg[4]);
// a filled rectangle in window pixels (the boot screen's progress bar)
void draw_rect(int left, int top, int width, int height, const float color[4]);
// RL-NX (the on-screen counter): frames actually presented per second, smoothed over about ten presents.
// Not the guest's 59.9 - the game paces itself on the emulated VI and keeps saying 60 whatever the
// renderer manages (11-17 a second in level 1), and that gap is the performance story. R2_FPS=0 hides it.
float overlay_fps();
void surface_size(int* w, int* h);  // RL-NX: swapchain pixels (the - menu centres its panel)
// RL-NX (Stage202): the - menu's picture, RL-NX (Stage203) and the FPS counter's (pattern.cpp); render worker, inside the present pass
enum { kPictureMenu = 0, kPictureFps = 1, kPictureBoot = 2 };  // RL-NX (Stage203)
void menu_picture_changed(int which, int x0, int y0, int x1, int y1);  // this part of it is new
void menu_picture_draw(int which, const uint32_t* pixels, int w, int h, int left, int top);
void menu_picture_release(int which);                       // the menu is closed: gives its memory back
bool overlay_fps_enabled();
void overlay_fps_set(bool on);  // RL-NX: the - menu's FRAME RATE row

// ---- logging -------------------------------------------------------------------------------------
void dklog(const char* format, ...) __attribute__((format(printf, 1, 2)));
// The log written out to the SD card now: deko3d aborts without a word when a creation fails
// (release library: 2359-xxxx; SwitchWakerHD backend.cpp:141-150), so creations log what they are
// about to do and flush first.
void log_flush();
// the calling thread (render worker, uam worker) allocates host memory, never the game's JKRHeaps
void host_alloc_thread();
[[noreturn]] void fatal(const char* format, ...) __attribute__((format(printf, 1, 2)));
// The queue is in an error state after a GPU fault, and deko3d aborts on any call that touches it:
// checked before each submit, acquire and present.
void check_queue(const char* before);
// a run option from the process environment (unset on the console, so the default applies):
// unset or empty -> def, "0" -> false, anything else -> true
bool env_flag(const char* name, bool def);
long env_long(const char* name, long def);

inline uint64_t now_ns() {
    uint64_t ticks;
    asm volatile("mrs %0, cntpct_el0" : "=r"(ticks));
    return ticks * 625 / 12;  // 19.2 MHz
}

}  // namespace swdk
