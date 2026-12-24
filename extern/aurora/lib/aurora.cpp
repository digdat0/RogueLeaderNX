#include <aurora/aurora.h>
#include <aurora/time.hpp>

#ifdef AURORA_ENABLE_GX
#include "gfx/resources.hpp"
#include "gfx/frame.hpp"
#include "gfx/efb.hpp"
#include "gfx/present_target.hpp"
#include "gfx/recording.hpp"
#include "gfx/render_worker.hpp"
#include "gx/command_processor.hpp"
#include "gx/fifo.hpp"
#include "gx/gx.hpp"
#include "gx/texture.hpp"
#include "imgui.hpp"
#include "webgpu/gpu.hpp"
#include "webgpu/gpu_prof.hpp"
#include <webgpu/webgpu_cpp.h>
#endif

#ifdef AURORA_ENABLE_RMLUI
#include "rmlui.hpp"
#endif

#include "gamepad.hpp"
#include "internal.hpp"
#include "thread.hpp"
#include "window.hpp"
#include "input/lifecycle.hpp"

#include <SDL3/SDL_filesystem.h>
#include <SDL3/SDL_init.h>
#include <magic_enum.hpp>
#include <mutex>
#include <atomic>  // RL-NX (Stage 7)
#if defined(__SWITCH__)
// RL-NX (Stage131): Defer dkQueueFlush on main frame submit when kartpad_deko_present follows immediately.
extern "C" void kartpad_deko_defer_submit_flush(bool defer);
extern "C" void kartpad_deko_flush_if_deferred();
#endif
#include <memory>  // RL-NX (Stage 7): std::make_shared

#include "system_info.hpp"
#include "tracy/Tracy.hpp"

namespace aurora {
AuroraConfig g_config;
uint32_t g_sdlCustomEventsStart;
char g_gameName[4];

namespace {
constexpr Module Log{"aurora"};

#ifdef AURORA_ENABLE_GX
// GPU
using webgpu::g_device;
using webgpu::g_queue;

gx::fifo::ProcessingMode to_fifo_processing_mode(AuroraGxProcessingMode mode) noexcept {
  switch (mode) {
  case GX_PROCESSING_INLINE:
    return gx::fifo::ProcessingMode::Inline;
  case GX_PROCESSING_DRAIN:
    return gx::fifo::ProcessingMode::Drain;
  case GX_PROCESSING_THREAD:
  default:
    return gx::fifo::ProcessingMode::Thread;
  }
}
#endif

#ifdef AURORA_ENABLE_GX
constexpr std::array PreferredBackendOrder{
#ifdef ENABLE_BACKEND_WEBGPU
    BACKEND_WEBGPU,
#endif
#ifdef DAWN_ENABLE_BACKEND_D3D12
    BACKEND_D3D12,
#endif
#ifdef DAWN_ENABLE_BACKEND_METAL
    BACKEND_METAL,
#endif
#ifdef DAWN_ENABLE_BACKEND_VULKAN
    BACKEND_VULKAN,
#endif
#ifdef DAWN_ENABLE_BACKEND_D3D11
    BACKEND_D3D11,
#endif
// #ifdef DAWN_ENABLE_BACKEND_DESKTOP_GL
//     BACKEND_OPENGL,
// #endif
#ifdef DAWN_ENABLE_BACKEND_OPENGLES
    BACKEND_OPENGLES,
#endif
#ifdef DAWN_ENABLE_BACKEND_NULL
    BACKEND_NULL,
#endif
};
#else
constexpr std::array<AuroraBackend, 0> PreferredBackendOrder{};
#endif

std::mutex g_surfaceChangeMutex;
bool g_initialFrame = false;
bool g_gamepadInitialized = false;
#ifdef AURORA_ENABLE_GX
bool g_imguiFrame = false;
// RL-NX (Stage 7): frame overlap (end_frame). On by default; the - menu's FRAME OVERLAP row turns it off.
std::atomic_bool g_frameOverlap{true};
std::atomic_bool g_gfxFrameOpen{false};    // a gfx frame is open for recording (written at frame boundaries)
bool g_nextFrameBegun = false;             // producer: the last boundary opened the next frame
std::atomic_bool g_boundaryXfbState{false}; // the XFB state the boundary saw (begin_frame's ImGui test)

void initialize_ui(const AuroraWindowSize& size) {
  if (gfx::xfb_target() == gfx::InvalidPresentTarget) {
    return;
  }

  if (!imgui::is_initialized() && (window::get_sdl_window() || g_config.imGuiInitCallback)) {
    imgui::create_context();
    if (g_config.imGuiInitCallback) {
      g_config.imGuiInitCallback(&size);
    }
    imgui::initialize();
  }

#ifdef AURORA_ENABLE_RMLUI
  if (!rmlui::is_initialized()) {
    rmlui::initialize(size);
  }
#endif
}
#endif

AuroraInfo initialize(int argc, char* argv[], const AuroraConfig& config) noexcept {
  g_config = config;
  Log.info("Aurora initializing");
  log_system_information();
  if (g_config.appName == nullptr) {
    g_config.appName = "Aurora";
  } else {
    g_config.appName = strdup(g_config.appName);
  }
  if (g_config.userPath == nullptr) {
    g_config.userPath = SDL_GetPrefPath(nullptr, g_config.appName);
  } else {
    g_config.userPath = strdup(g_config.userPath);
  }
  if (g_config.cachePath == nullptr) {
    g_config.cachePath = SDL_GetPrefPath(nullptr, g_config.appName);
  } else {
    g_config.cachePath = strdup(g_config.cachePath);
  }
  if (g_config.resourcesPath == nullptr) {
    g_config.resourcesPath = SDL_GetBasePath();
  } else {
    g_config.resourcesPath = strdup(g_config.resourcesPath);
  }
  if (g_config.msaa == 0) {
    g_config.msaa = 1;
  }
  if (g_config.maxTextureAnisotropy == 0) {
    g_config.maxTextureAnisotropy = 16;
  }
  const bool managedWindow = g_config.surface.type == AURORA_SURFACE_SDL_MANAGED;
#ifdef AURORA_ENABLE_GX
  gfx::efb::initialize(g_config.surface);
#endif
  AURORA_ASSERT(window::initialize(), "Error initializing window");

  g_sdlCustomEventsStart = 0;
  if (SDL_WasInit(SDL_INIT_EVENTS)) {
    g_sdlCustomEventsStart = SDL_RegisterEvents(static_cast<int>(window::CustomEvent::End));
    AURORA_ASSERT(g_sdlCustomEventsStart != static_cast<uint32_t>(-1), "Failed to allocate user events: {}",
                  SDL_GetError());
  }
  AURORA_ASSERT(window::initialize_event_watch(), "Error initializing SDL event watch");

#ifdef AURORA_ENABLE_GX
  /* Attempt to create a window using the calling application's desired backend */
  AuroraBackend selectedBackend = config.desiredBackend;
  const auto tryBackend = [&](AuroraBackend backend) {
    if (managedWindow && !window::create_window(backend)) {
      return false;
    }
    if (webgpu::initialize(backend, config.allowCpuAdapter)) {
      return true;
    }
    if (managedWindow) {
      window::destroy_window();
    }
    return false;
  };
  bool initialized = selectedBackend != BACKEND_AUTO && tryBackend(selectedBackend);
  if (!initialized) {
    for (const auto backend : PreferredBackendOrder) {
      selectedBackend = backend;
      if (tryBackend(backend)) {
        initialized = true;
        break;
      }
    }
  }
  AURORA_ASSERT(initialized, "Error initializing graphics for surface type {}", static_cast<int>(config.surface.type));

  // Initialize SDL_Renderer for ImGui when we can't use a Dawn backend
  if (managedWindow && webgpu::g_backendType == wgpu::BackendType::Null) {
    AURORA_ASSERT(window::create_renderer(), "Failed to initialize SDL renderer: {}", SDL_GetError());
  }
#else
  AuroraBackend selectedBackend = BACKEND_NULL;
  if (managedWindow) {
    AURORA_ASSERT(window::create_window(BACKEND_NULL), "Error creating window: {}", SDL_GetError());
    AURORA_ASSERT(window::create_renderer(), "Failed to initialize SDL renderer: {}", SDL_GetError());
  }
#endif

  window::show_window();
  thread::set_current({
      .name = "Main thread",
      .affinity = thread::Affinity::SharedCache,
  });

#ifdef AURORA_ENABLE_GX
  gfx::initialize();
  gx::fifo::init(to_fifo_processing_mode(g_config.gxProcessingMode));
#endif
  const auto size = window::get_window_size();
  Log.info("Using framebuffer size {}x{} scale {}", size.fb_width, size.fb_height, size.scale);
#ifdef AURORA_ENABLE_GX
  initialize_ui(size);
#endif

  g_initialFrame = true;
  g_config.desiredBackend = selectedBackend;
  return {
      .backend = selectedBackend,
      .userPath = g_config.userPath,
      .cachePath = g_config.cachePath,
      .window = window::get_sdl_window(),
      .windowSize = size,
  };
}

void shutdown() noexcept {
  if (input::detail::wpad_shutdown) {
    input::detail::wpad_shutdown();
  }
#ifdef AURORA_ENABLE_GX
  gx::fifo::shutdown();
  gfx::render_worker::synchronize();
#ifdef AURORA_ENABLE_RMLUI
  rmlui::shutdown();
#endif
  imgui::shutdown();
  gfx::shutdown();
  webgpu::shutdown();
#endif
  if (g_gamepadInitialized) {
    gamepad::shutdown();
  }
  g_gamepadInitialized = false;
  window::shutdown();
}

const AuroraEvent* update() noexcept {
  ZoneScoped;
  if (g_initialFrame) {
    g_initialFrame = false;
    if (window::surface_type() != AURORA_SURFACE_HEADLESS) {
      gamepad::initialize();
      g_gamepadInitialized = true;
    }
  }
  const auto* events = window::poll_events();
  if (input::detail::wpad_update) {
    input::detail::wpad_update();
  }
  return events;
}

bool begin_frame() noexcept {
#ifdef AURORA_ENABLE_GX
  if(gx::native::active()&&!rlnxGxScheduledActive())gx::native::synchronize(); // RL-NX: Stage73 queued boundaries own preparation state.
#endif
  ZoneScoped;
#ifdef AURORA_ENABLE_GX
  if (!window::prepare_frame()) {
    return false;
  }

  // RL-NX (Stage 7): with frame overlap the FIFO thread already opened this frame at the last frame boundary
  // (end_frame below); otherwise open it here, as upstream does.
  bool xfbState;
  if (g_nextFrameBegun) {
    g_nextFrameBegun = false;
    xfbState = g_boundaryXfbState.load(std::memory_order_acquire);
  } else {
    // Apply pending viewport policy before beginning the frame
    gx::update();
    if (!gfx::begin_frame()) {
      return false;
    }
    g_gfxFrameOpen.store(true, std::memory_order_relaxed);
    xfbState = static_cast<bool>(gfx::efb::applied_state().xfb.state);
  }

  const auto size = window::get_window_size();
  initialize_ui(size);
  g_imguiFrame = xfbState && imgui::is_initialized();
  if (g_imguiFrame) {
    imgui::new_frame(size);
  }
  gx::fifo::begin_frame();
#endif
  return true;
}

#ifdef AURORA_ENABLE_GX
#if defined(RL_NX_PCTEST)
// RL-NX (Stage173): PC test program: every R2_SHOT_EVERY-th frame's picture goes to R2_SHOT_DIR as a .ppm file.
void pc_shot(const webgpu::TextureWithSampler& src, uint32_t frame) {
  const uint32_t w = src.size.width, h = src.size.height, stride = (w * 4 + 255) & ~255u;
  const wgpu::BufferDescriptor bd{.usage = wgpu::BufferUsage::CopyDst | wgpu::BufferUsage::MapRead, .size = uint64_t(stride) * h};
  const auto buffer = webgpu::g_device.CreateBuffer(&bd);
  const auto encoder = webgpu::g_device.CreateCommandEncoder();
  const wgpu::TexelCopyTextureInfo from{.texture = src.texture};
  const wgpu::TexelCopyBufferInfo to{.layout = {.bytesPerRow = stride, .rowsPerImage = h}, .buffer = buffer};
  const wgpu::Extent3D size{w, h, 1};
  encoder.CopyTextureToBuffer(&from, &to, &size);
  const auto commands = encoder.Finish();
  g_queue.Submit(1, &commands);
  const bool bgra = src.format == wgpu::TextureFormat::BGRA8Unorm;
  buffer.MapAsync(wgpu::MapMode::Read, 0, bd.size, wgpu::CallbackMode::AllowSpontaneous,
                  [=](wgpu::MapAsyncStatus status, wgpu::StringView) {
    if (status != wgpu::MapAsyncStatus::Success) return;
    const auto* p = static_cast<const uint8_t*>(buffer.GetConstMappedRange());
    const char* dir = getenv("R2_SHOT_DIR");
    char path[512];
    snprintf(path, sizeof path, "%s/%06u.ppm", dir ? dir : ".", frame);
    if (FILE* f = fopen(path, "wb")) {
      fprintf(f, "P6\n%u %u\n255\n", w, h);
      std::vector<uint8_t> row(w * 3);
      for (uint32_t y = 0; y < h; ++y) {
        for (uint32_t x = 0; x < w; ++x) {
          const uint8_t* s = p + uint64_t(y) * stride + x * 4;
          row[x * 3] = s[bgra ? 2 : 0]; row[x * 3 + 1] = s[1]; row[x * 3 + 2] = s[bgra ? 0 : 2];
        }
        fwrite(row.data(), 1, row.size(), f);
      }
      fclose(f);
    }
    buffer.Unmap();
  });
}
#endif
// RL-NX (Stage 7): the end of a frame's recording: texture housekeeping, the open pass, the XFB present and the
// hand-off to the render worker. Runs on the producer after a drain, or on the FIFO thread at a frame boundary.
void submit_frame(imgui::DrawData drawData) noexcept {
  gx::texture::end_frame();
  gfx::finish();
  const auto efb = gfx::efb::applied_state();
  wgpu::BindGroup rmlBindGroup;
  bool rmlOverlay = false;
#ifdef AURORA_ENABLE_RMLUI
  if (efb.xfb.state && efb.xfb.size.native_fb_width && efb.xfb.size.native_fb_height && rmlui::is_initialized()) {
    const auto source = gfx::detail::xfb_present_source();
    const auto viewport = webgpu::calculate_present_viewport(
        efb.xfb.size.native_fb_width, efb.xfb.size.native_fb_height, source.size.width, source.size.height);
    auto rmlFrame = rmlui::record_frame(viewport, source);
    rmlBindGroup = std::move(rmlFrame.bindGroup);
    rmlOverlay = rmlFrame.overlay;
  }
#endif
  gfx::detail::record_xfb_present(std::move(drawData), std::move(rmlBindGroup), rmlOverlay);
#if defined(RL_NX_PCTEST) // RL-NX (Stage173)
  static const uint32_t shotEvery = [] { const char* e = getenv("R2_SHOT_EVERY"); return e ? uint32_t(atoi(e)) : 0u; }();
  const uint32_t shotFrame = gfx::current_frame();
  webgpu::TextureWithSampler shot{};
  // RL-NX (Stage175): R2_SHOT_RANGE=<from>-<to>: only these frames (a dense series of one place)
  static const auto shotRange = [] { std::pair<uint32_t, uint32_t> r{0, UINT32_MAX}; if (const char* e = getenv("R2_SHOT_RANGE")) sscanf(e, "%u-%u", &r.first, &r.second); return r; }();
  if (shotEvery && shotFrame % shotEvery == 0 && shotFrame >= shotRange.first && shotFrame <= shotRange.second) shot = gfx::detail::xfb_present_source();
  gfx::end_frame([shot, shotFrame](wgpu::CommandEncoder& encoder, std::vector<gfx::AfterSubmitCallback> callbacks) {
#else
  gfx::end_frame([](wgpu::CommandEncoder& encoder, std::vector<gfx::AfterSubmitCallback> callbacks) {
#endif
    constexpr wgpu::CommandBufferDescriptor cmdBufDescriptor{.label = "Redraw command buffer"};
    const auto commands = encoder.Finish(&cmdBufDescriptor);
    // RL-NX (Stage131): Defer dkQueueFlush on the frame submit when present callbacks follow immediately
    // (kartpad_deko_present flushes via dkQueuePresentImage); flush afterwards if no present ran.
#if defined(__SWITCH__)
    const bool deferFlush = !callbacks.empty();
    if (deferFlush) {
      kartpad_deko_defer_submit_flush(true);
    }
#endif
    {
      ZoneScopedN("Queue Submit");
      g_queue.Submit(1, &commands);
    }
#if defined(__SWITCH__)
    if (deferFlush) {
      kartpad_deko_defer_submit_flush(false);
    }
#endif
    for (auto& callback : callbacks) {
      if (callback) {
        callback();
      }
    }
#if defined(__SWITCH__)
    if (deferFlush) {
      kartpad_deko_flush_if_deferred();
    }
#endif
#if defined(RL_NX_PCTEST) // RL-NX (Stage173)
    if (shot.texture) pc_shot(shot, shotFrame);
#endif

    TracyPlotConfig("aurora: lastVertSize", tracy::PlotFormatType::Memory, false, true, 0);
    TracyPlotConfig("aurora: lastUniformSize", tracy::PlotFormatType::Memory, false, true, 0);
    TracyPlotConfig("aurora: lastIndexSize", tracy::PlotFormatType::Memory, false, true, 0);
    TracyPlotConfig("aurora: lastStorageSize", tracy::PlotFormatType::Memory, false, true, 0);
    TracyPlotConfig("aurora: lastTextureUploadSize", tracy::PlotFormatType::Memory, false, true, 0);

    const auto& stats = gfx::detail::resources().stats;
    TracyPlot("aurora: queuedPipelines", static_cast<int64_t>(stats.queuedPipelines));
    TracyPlot("aurora: createdPipelines", static_cast<int64_t>(stats.createdPipelines));
    TracyPlot("aurora: drawCallCount", static_cast<int64_t>(stats.drawCallCount));
    TracyPlot("aurora: mergedDrawCallCount", static_cast<int64_t>(stats.mergedDrawCallCount));
    TracyPlot("aurora: lastVertSize", static_cast<int64_t>(stats.lastVertSize));
    TracyPlot("aurora: lastUniformSize", static_cast<int64_t>(stats.lastUniformSize));
    TracyPlot("aurora: lastIndexSize", static_cast<int64_t>(stats.lastIndexSize));
    TracyPlot("aurora: lastStorageSize", static_cast<int64_t>(stats.lastStorageSize));
    TracyPlot("aurora: lastTextureUploadSize", static_cast<int64_t>(stats.lastTextureUploadSize));
  });
}

// RL-NX (Stage 7): frame overlap (ported from SFA-NX). With it on and the FIFO on its own thread, the frame's ImGui
// data is frozen here and the rest is queued behind the frame's commands: the FIFO thread ends the recording,
// submits it and opens the next frame (gx::update + gfx::begin_frame), and begin_frame finds it open. The producer
// (RL-NX's GX bridge worker) goes straight on with the next frame instead of waiting for this one to be decoded.
// Off: drain and submit here, as upstream does. The - menu's FRAME OVERLAP row switches it (aurora_set_frame_overlap).
void end_frame() noexcept {
  if(gx::native::active()&&!rlnxGxScheduledActive())gx::native::synchronize(); // RL-NX: Stage73 retain asynchronous frame handoff.
  ZoneScoped;
  imgui::DrawData drawData;
  if (g_imguiFrame) {
    drawData = imgui::freeze();
    g_imguiFrame = false;
  }
  if (g_frameOverlap.load(std::memory_order_relaxed) &&
      gx::fifo::processing_mode() == gx::fifo::ProcessingMode::Thread) {
    gx::fifo::set_frame_inactive();
    auto frozen = std::make_shared<imgui::DrawData>(std::move(drawData));
    gx::fifo::end_frame_async([frozen] {
      gx::fifo::clear_draw_cache();
      if (g_gfxFrameOpen.load(std::memory_order_relaxed)) {
        submit_frame(std::move(*frozen));
      }
      gx::update();
      g_gfxFrameOpen.store(gfx::begin_frame(), std::memory_order_relaxed);
      g_boundaryXfbState.store(static_cast<bool>(gfx::efb::applied_state().xfb.state), std::memory_order_release);
    });
    g_nextFrameBegun = true;
    return;
  }
  gx::fifo::drain();
  gx::fifo::end_frame();
  if (g_gfxFrameOpen.exchange(false, std::memory_order_relaxed)) {
    submit_frame(std::move(drawData));
  }
}
#else
void end_frame() noexcept {}
#endif
} // namespace
} // namespace aurora

// C API bindings
AuroraInfo aurora_initialize(int argc, char* argv[], const AuroraConfig* config) {
  return aurora::initialize(argc, argv, *config);
}
void aurora_shutdown() { aurora::shutdown(); }
const AuroraEvent* aurora_update() { return aurora::update(); }
bool aurora_begin_frame() { return aurora::begin_frame(); }
void aurora_end_frame() { aurora::end_frame(); }
#ifdef AURORA_ENABLE_GX
// RL-NX (Stage 7): frame overlap switch (switch/src/menu_switch.cpp FRAME OVERLAP, prof_switch.cpp profile header)
extern "C" void aurora_set_frame_overlap(bool value) { aurora::g_frameOverlap.store(value, std::memory_order_relaxed); }
extern "C" bool aurora_frame_overlap() { return aurora::g_frameOverlap.load(std::memory_order_relaxed); }
#endif
SDL_Window* aurora_get_window() { return aurora::window::get_sdl_window(); }
AuroraWindowSize aurora_get_window_size() { return aurora::window::get_window_size(); }

void aurora_set_surface_size(uint32_t width, uint32_t height, float scale) {
#ifdef AURORA_ENABLE_GX
  if (aurora::window::surface_type() == AURORA_SURFACE_SDL_MANAGED) {
    aurora::Log.warn("aurora_set_surface_size: use VISetWindowSize for SDL managed windows");
    return;
  }

  const auto oldSize = aurora::gfx::efb::pending_size();
  aurora::gfx::resize_present_target(aurora::gfx::xfb_target(), width, height, scale);
  aurora::gfx::efb::set_display_size(width, height, scale);
  aurora::window::queue_size_events(oldSize, aurora::gfx::efb::pending_size());
#endif
}

bool aurora_set_surface(const AuroraSurfaceDesc* desc) {
#ifdef AURORA_ENABLE_GX
  std::lock_guard lock{aurora::g_surfaceChangeMutex};
  const AuroraSurfaceDesc next = desc ? *desc : AuroraSurfaceDesc{.type = AURORA_SURFACE_HEADLESS};
  if (!aurora::webgpu::g_device) {
    return false;
  }

  const auto oldSize = aurora::gfx::efb::pending_size();
  if (!aurora::gfx::present::replace_xfb_surface(next)) {
    return false;
  }

  aurora::window::set_surface_type(next.type);
  aurora::window::queue_size_events(oldSize, aurora::gfx::efb::pending_size());
  return true;
#else
  return false;
#endif
}

AuroraBackend aurora_get_backend() { return aurora::g_config.desiredBackend; }
const AuroraBackend* aurora_get_available_backends(size_t* count) {
  if (count != nullptr) {
    *count = aurora::PreferredBackendOrder.size();
  }
  return aurora::PreferredBackendOrder.data();
}
void aurora_set_log_level(AuroraLogLevel level) { aurora::g_config.logLevel = level; }
void aurora_set_pause_on_focus_lost(bool value) { aurora::g_config.pauseOnFocusLost = value; }
void aurora_set_background_input(bool value) {
  aurora::g_config.allowJoystickBackgroundEvents = value;
  aurora::window::set_background_input(value);
}
void aurora_set_resampler(AuroraSampler sampler) {
#ifdef AURORA_ENABLE_GX
  aurora::webgpu::set_resampler(sampler);
#else
  (void)sampler;
#endif
}
void aurora_set_timescale(float scale) { aurora::time::set_scale(scale); }
float aurora_get_timescale() { return aurora::time::scale(); }

namespace aurora::input::detail {
void (*wpad_update)() = nullptr;
void (*wpad_shutdown)() = nullptr;
} // namespace aurora::input::detail
