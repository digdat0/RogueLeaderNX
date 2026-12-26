// Native deko3d adapter, part 4: presentation of a finished frame, and depth snapshots that
// serve the game's CPU depth reads a frame late without stalling the GPU. See
// backend_internal.h for the whole adapter.
#include "backend_internal.h"
#include "../../src/runtime/gfx/resolution.h"  // RL-NX (Stage170)
#include <atomic>

#include "present_fsh_dksh.h"
#include "present_vsh_dksh.h"

// RL-NX (Stage157): Preload presentation shaders before shader caches so a full code block can never starve them.
namespace {
DkShader g_presentVs{}, g_presentFs{};
bool g_presentLoaded = false;
} // namespace

// RL-NX (Stage170): RESOLUTION "960X720 BARS" shows the 4:3 picture in its own shape (set by gx_bridge.cpp).
static std::atomic<bool> g_presentBars{false};
extern "C" void rlnxPresentBars(int on) { g_presentBars.store(on != 0, std::memory_order_relaxed); }

namespace swdk {
void present_shaders_preload() {
  if (g_presentLoaded)
    return;
  g_presentLoaded = swdk::code_load(g_presentVs, present_vsh_dksh, present_vsh_dksh_size, "present vertex") &&
                    swdk::code_load(g_presentFs, present_fsh_dksh, present_fsh_dksh_size, "present fragment");
  if (!g_presentLoaded)
    swdk::fatal("Cannot load presentation shaders");
}
} // namespace swdk
// Presents Aurora's finished frame texture: draws it scaled to the 1280x720 swapchain image with a
// linear filter (shaders/present_*.glsl) and queues the image for display. Called from Aurora's end of
// frame on the render worker.
void kartpad_deko_present(WGPUTexture texture, unsigned width, unsigned height, unsigned x, unsigned y) {
  // The swapchain image first, without the renderer's lock: the window's dequeue blocks until the
  // display gives an image back (about 1 ms a present), and the frame worker's next frame waited
  // for the lock all that time (dk.h PresentImage).
  swdk::PresentImage image;
  const bool acquired = swdk::present_acquire(&image);
  kd::QueueLock queueLock;
  // RL-NX (Stage131): Scope kd::mutex strictly to texture lookup + DkImageView snapshot; release before
  // swdk::frame_present() so R1 does not stall in svcArbitrateLock during dkQueueSubmitCommands/PresentImage.
  DkImageView presentView{};
  uint32_t imageWidth = 0, imageHeight = 0;  // RL-NX (Stage173)
  {
    kd::Lock l(kd::mutex);
    static bool firstGameSnapshot = true;
    if (firstGameSnapshot) {
      swdk::dklog("first game snapshot: %ux%u, native present", width, height);
      // RL-NX diagnostic (R2_DRAW_LOG): which texture the picture is taken from. A presented image that holds
      // a band of the frame is only the draws' fault if this is the target they went into.
      if (const auto *pt = kd::find_texture(texture); pt && pt->valid)
        swdk::dklog("present from %s %ux%u", pt->label.c_str(), pt->width, pt->height);
      firstGameSnapshot = false;
    }
    kd::open();
    auto *t = kd::find_texture(texture);
    if (!t || !t->valid)
      swdk::fatal("Missing presentation image");
    presentView = kd::level_view(t, 0);
    imageWidth = t->width; imageHeight = t->height;  // RL-NX (Stage173)
    if (swdk::capture_frame()) {
      swdk::capture_image(presentView, t->width, t->height, t->format, "snapshot");
    }
  }
  struct Picture {
    DkImageView view;
    DkShader vs, fs;
    uint32_t width, height;  // RL-NX (Stage170)
    bool bars;
    uint32_t x, y, imageWidth, imageHeight;  // RL-NX (Stage173)
  };
  // RL-NX (Stage157): Ensure presentation shaders are loaded (already preloaded at init before shader caches).
  swdk::present_shaders_preload();
  Picture picture{presentView, g_presentVs, g_presentFs, width, height, g_presentBars.load(std::memory_order_relaxed),
                  x, y, imageWidth, imageHeight};
  swdk::frame_present(
      [](void *data, int stage) {
        if (stage != 1)
          return;
        kd::GpuCheckpoint checkpoint("presentation draw", swdk::R.width, swdk::R.height);
        auto &p = *static_cast<Picture *>(data);
        kd::barrier();
        swdk::bind_2d_state(false);
        const auto rect = p.bars ? rlnx::resolution::barsRect(swdk::R.width, swdk::R.height, p.width, p.height)
                                 : rlnx::resolution::Rect{0, 0, swdk::R.width, swdk::R.height};  // RL-NX (Stage170)
        swdk::set_view(rect.x, rect.y, rect.w, rect.h);
        // RL-NX (Stage173): the draw covers the whole image, so for a picture that is part of it the viewport is made larger
        // until the picture fills the rectangle; the scissor (set above) cuts the rest.
        if (p.x || p.y || p.width != p.imageWidth || p.height != p.imageHeight) {
          const float sx = float(rect.w) / float(p.width), sy = float(rect.h) / float(p.height);
          const DkViewport vp{float(rect.x) - float(p.x) * sx, float(rect.y) - float(p.y) * sy, float(p.imageWidth) * sx,
                              float(p.imageHeight) * sy, 0.0f, 1.0f};
          dkCmdBufSetViewports(swdk::R.cmd, 0, &vp, 1);
        }
        uint32_t slot = swdk::image_slot_alloc();
        swdk::write_image_view_descriptor(slot, p.view);
        DkResHandle handle = dkMakeTextureHandle(slot, swdk::kSamplerLinearClamp);
        const DkShader *sh[] = {&p.vs, &p.fs};
        swdk::code_make_visible();
        dkCmdBufBindVtxAttribState(swdk::R.cmd, nullptr, 0);
        dkCmdBufBindVtxBufferState(swdk::R.cmd, nullptr, 0);
        dkCmdBufBindShaders(swdk::R.cmd, DkStageFlag_Vertex | DkStageFlag_Fragment, sh, 2);
        dkCmdBufBindTextures(swdk::R.cmd, DkStage_Fragment, 0, &handle, 1);
        dkCmdBufDraw(swdk::R.cmd, DkPrimitive_Triangles, 3, 1, 0, 0);
        kd::gpu_timing_present();
        swdk::image_slot_free(slot);
        if (p.bars) swdk::set_view(0, 0, swdk::R.width, swdk::R.height);  // RL-NX (Stage170): the overlay uses the whole window
        // RL-NX: the frame-rate counter, top middle, over the game's picture. It reads real presents, not
        // the guest's retraces, so it shows what the port is actually managing (11-17 a second in level 1
        // while the guest's own line says 59.9). Same 3x5 text box the boot screen draws, same pass.
        if (swdk::overlay_fps_enabled()) {
          char line[16];
          std::snprintf(line, sizeof line, "FPS %d", int(swdk::overlay_fps() + 0.5f));
          const char *rows[1] = {line};
          static const float kFg[] = {1.0f, 1.0f, 1.0f, 1.0f};
          static const float kBg[] = {0.0f, 0.0f, 0.0f, 0.6f};
          const int kScale = int(swdk::R.height) / 180;  // 3x5 font: 4 window pixels a font pixel at 720p; RL-NX (Stage191): 6 at 1080p
          const int width = (int(std::strlen(line)) * 4 + 1) * kScale;
          swdk::draw_text(std::max(0, (int(swdk::R.width) - width) / 2), 8, kScale, rows, 1, kFg, kBg);
        }
        checkpoint.finish(true);
      },
      &picture, acquired ? &image : nullptr, /*fullWindow=*/!picture.bars); // one draw over the whole window; RL-NX (Stage170): bars need the clear
}

namespace kd {
// The game reads the depth buffer from the CPU (GameCube EFB peeks, e.g. for lens flares). Reading the live
// depth buffer would stall until the GPU finishes, so each frame's depth is copied into one of three
// buffers and reads use the newest copy whose fence has passed (one or two frames old). params maps the
// game's EFB coordinates onto the render target, reversed flips Aurora's reversed-Z depth back.
struct DepthSnapshot {
  Block data;
  DkFence fence{};
  bool pending = false, ready = false, reversed = true;
  uint64_t serial = 0;
  KartPadDepthParams params{};
};
std::array<DepthSnapshot, 3> depthSnapshots;
uint64_t depthSerial = 0;
// Guards depthSnapshots only. The main thread's depth reads (several per frame) used kd::mutex,
// which the render worker holds while it replays a whole frame in QueueSubmit: 3 ms/frame of main
// thread waiting on hardware (11192026-0924). The copy closure takes this inside kd::mutex; the
// read never takes kd::mutex, so the order is fixed.
std::mutex depthMutex;
// An R32 float image the size of the depth target, used to read hardware-compressed depth (below).
struct DepthScratch {
  DkImage image{};
  swdk::ImageAlloc mem;
  uint32_t width = 0, height = 0;
};
DepthScratch depthScratch;
// SFA-NX: with compression on, the copy engine cannot read the compressed depth target correctly, so the
// depth is first drawn into the float scratch image (draw_copy, which samples it through the 3D engine)
// and copied from there. Returns false when the target is not compressed (it is then copied directly).
static bool depth_as_float(View *v, uint32_t w, uint32_t h, DkImageView &out) {
  if (!v || !v->tex->hwCompression || v->tex->samples != 1 || (v->tex->width >> v->baseMip) != w ||
      (v->tex->height >> v->baseMip) != h)
    return false;
  auto &s = depthScratch;
  if (s.width != w || s.height != h) {
    if (s.mem.block)
      swdk::image_free_later(s.mem);
    s = {};
    DkImageLayoutMaker m;
    dkImageLayoutMakerDefaults(&m, swdk::R.device);
    m.type = DkImageType_2D;
    m.format = DkImageFormat_R32_Float;
    m.dimensions[0] = w;
    m.dimensions[1] = h;
    m.flags = DkImageFlags_UsageRender | DkImageFlags_Usage2DEngine;
    swdk::image_tile_size_fix(m, h);
    DkImageLayout layout;
    dkImageLayoutInitialize(&layout, &m);
    s.mem = swdk::image_alloc(uint32_t(dkImageLayoutGetSize(&layout)), dkImageLayoutGetAlignment(&layout));
    if (!s.mem.block)
      return false;
    dkImageInitialize(&s.image, &layout, s.mem.block, s.mem.offset);
    s.width = w;
    s.height = h;
    swdk::dklog("depth snapshot: compressed depth read through a %ux%u float image", w, h);
  }
  DkImageView target;
  dkImageViewDefaults(&target, &s.image);
  if (!draw_copy(v->view, target, w, h, DkScissor{0, 0, w, h}))
    return false;
  kd::barrier();
  dkImageViewDefaults(&out, &s.image);
  return true;
}
} // namespace kd
// Records the depth copy into the frame. If all three snapshots are still in flight the copy is skipped
// and reads keep using the previous one.
void kartpad_deko_depth_snapshot(WGPUCommandEncoder encoder, WGPUTextureView view,
                                 KartPadDepthParams params, bool reversed) {
  auto hold = kd::keep(view);
  kd::record(encoder, [hold, params, reversed] {
    std::lock_guard<std::mutex> dl(kd::depthMutex);
    kd::DepthSnapshot *slot = nullptr;
    for (auto &s : kd::depthSnapshots)
      if (!s.pending || dkFenceWait(&s.fence, 0) == DkResult_Success) {
        slot = &s;
        break;
      }
    if (!slot)
      return;
    const uint32_t bytes = params.srcWidth * params.srcHeight * 4;
    if (slot->data.size < bytes) {
      if (slot->data)
        swdk::block_free_deferred(slot->data.block);
      slot->data = swdk::block_create(bytes, "depth snapshot");
    }
    slot->params = params;
    slot->reversed = reversed;
    slot->serial = ++kd::depthSerial;
    slot->ready = false;
    slot->pending = true;
    kd::barrier();
    auto *v = kd::find_view(hold.Get());
    DkCopyBuf dst{slot->data.gpu, params.srcWidth * 4, bytes};
    DkImageRect rect{0, 0, 0, params.srcWidth, params.srcHeight, 1};
    DkImageView floatView;
    const bool asFloat = kd::depth_as_float(v, params.srcWidth, params.srcHeight, floatView);
    dkCmdBufCopyImageToBuffer(swdk::R.cmd, asFloat ? &floatView : &v->view, &rect, &dst, 0);
    kd::barrier();
    dkCmdBufSignalFence(swdk::R.cmd, &slot->fence, true);
  });
}
// One depth read at EFB position (x, y) from the newest finished snapshot, as the GameCube's 24-bit
// value. Returns false before the first snapshot completes.
bool kartpad_deko_depth_read(unsigned x, unsigned y, unsigned &z) {
  std::lock_guard<std::mutex> dl(kd::depthMutex);
  kd::DepthSnapshot *latest = nullptr;
  for (auto &s : kd::depthSnapshots) {
    if (s.pending && dkFenceWait(&s.fence, 0) == DkResult_Success) {
      s.pending = false;
      s.ready = true;
    }
    if (s.ready && (!latest || s.serial > latest->serial))
      latest = &s;
  }
  if (!latest)
    return false;
  const auto &p = latest->params;
  if (x >= p.dstWidth || y >= p.dstHeight)
    return false;
  int sx = std::clamp(int(std::floor(p.offsetX + (x + 0.5f) * p.scaleX)), 0, int(p.srcWidth) - 1),
      sy = std::clamp(int(std::floor(p.offsetY + (y + 0.5f) * p.scaleY)), 0, int(p.srcHeight) - 1);
  float f;
  memcpy(&f, latest->data.cpu + (uint64_t(sy) * p.srcWidth + sx) * 4, 4);
  if (latest->reversed)
    f = 1 - f;
  z = std::min(uint32_t(std::clamp(f, 0.f, 1.f) * 16777216.f + 0.5f), 0xFFFFFFu);
  return true;
}

// SwitchWaker's host heap and thread hooks have no game-heap equivalent here.
// Hooks the imported SwitchWaker code calls; in SFA-NX they do nothing or map onto the KartPad thread API.
void JKRPcBeginHostAlloc() {}
extern "C" void cos_switch_flush_logs() {
  fflush(stdout);
  fflush(stderr);
}
extern "C" int kartpad_thread_apply(int, int);
extern "C" void cos_switch_thread_role(int) { kartpad_thread_apply(3, 0); }
