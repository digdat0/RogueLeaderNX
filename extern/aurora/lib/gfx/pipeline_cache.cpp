#include "pipeline_cache.hpp"

#include "clear.hpp"
#include "frame_packet.hpp"
#include "resources.hpp"
#include "hash.hpp"
#include "../gx/pipeline.hpp"
#include "../gx/uber.hpp"
#include "../gx/cache_validation.hpp" // RL-NX: reject unusable persisted configs before the shader worker sees them.
#include "../io.hpp"
#ifdef AURORA_ENABLE_RMLUI
#include "../rmlui/pipeline.hpp"
#endif
#include "../sqlite_utils.hpp"
#include "../webgpu/gpu.hpp"

#ifdef _WIN32
#include <io.h> // RL-NX (Stage174): _commit
#else
#include <unistd.h>
#endif
#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstring>
#include <memory>
#include <vector>
#ifdef __SWITCH__
#include <unistd.h>
#endif
#include <condition_variable>
#include <deque>
#include <filesystem>
#include <functional>
#include <limits>
#include <mutex>
#include <optional>
#include <ranges>
#include <variant>
#include <thread>

#include <SDL3/SDL_iostream.h>
#include <absl/container/flat_hash_map.h>
#include <absl/container/flat_hash_set.h>
#include <fmt/format.h>
#include <tracy/Tracy.hpp>

namespace aurora::gfx {
static Module Log("aurora::gfx::pipeline_cache");

constexpr int PipelineCacheSchema = 1;
constexpr const char* InitialPipelineCacheName = "initial_pipeline_cache.db";
constexpr const char* SdlVfsName = "aurora_pipeline_cache_sdl_vfs";

using NewPipelineCallback = std::function<CompiledPipeline()>;

#ifdef __SWITCH__
// RL-NX (Stage174): the loading screen's bar (switch/deko/device.cpp). Main thread, before the renderer's threads draw.
extern "C" void rlBootProgress(float fraction, const char* detail);
#endif

struct PendingPipeline {
  PipelineRef hash;
  NewPipelineCallback create;
};

struct PipelineCacheWrite {
  ShaderType type;
  PipelineRef hash;
  uint32_t configVersion;
  ByteBuffer config;
  uint32_t firstFrameUsed = UINT32_MAX;
};

using SavedPipelineConfig = std::variant<gx::PipelineConfig, clear::PipelineConfig
#ifdef AURORA_ENABLE_RMLUI
                                         ,
                                         rmlui::PipelineConfig
#endif
                                         >;

struct KnownPipeline {
  ShaderType type;
  SavedPipelineConfig config;
  uint32_t firstFrameUsed;
};

struct SdlVfsSqliteFile {
  sqlite3_file base;
  // RL-NX (Stage174): the whole file, read once when it is opened. SQLite asks for one 4 KiB page at a time in no useful
  // order, which cost 26 to 57 s per start on the SD card; one pass over the file takes about half a second.
  std::vector<uint8_t>* data = nullptr;
};

static std::mutex g_pipelineMutex;
// RL-NX (Stage120): Monotonic clear epoch for lock-free lazy TLS caches (g_pipelines/g_knownPipelines are append-only until shutdown).
static std::atomic<uint32_t> g_pipelineClearEpoch{1};
static bool g_hasPipelineThread = false;
static size_t g_pipelinesPerFrame = 0;
// For synchronous pipeline fallback (OpenGL)
#ifdef NDEBUG
constexpr size_t BuildPipelinesPerFrame = 5;
#else
constexpr size_t BuildPipelinesPerFrame = 1;
#endif
// Several workers: creating a pipeline is mostly compiling its shaders (~25 ms each without
// Dawn's blob cache, e.g. after a graphics driver update), and a game's whole cache is built at
// startup. Pipeline building shares nothing but the device, which the one worker already used
// next to the render threads.
static std::vector<std::thread> g_pipelineThreads;
static std::atomic_bool g_pipelineThreadEnd = false;
static std::condition_variable g_pipelineQueueCv;
static std::condition_variable g_pipelineReadyCv;
static absl::flat_hash_map<PipelineRef, CompiledPipeline> g_pipelines;
static absl::flat_hash_map<HashType, KnownPipeline> g_knownPipelines;
static std::optional<uint64_t> g_pipelineLayoutKey;
static std::deque<PendingPipeline> g_pipelineQueue;
static std::deque<PendingPipeline> g_backgroundPipelineQueue;
static absl::flat_hash_set<PipelineRef> g_pendingPipelines;
static std::atomic_bool g_gpuCachePrunePending = false;

// RL-NX (Stage174): pipelines met on this machine that the bundled list does not have, appended to one flat file. The database
// that used to hold both (pipeline_cache.db) is neither read nor written any more; it stays on the card for older builds.
static std::FILE* g_localFile = nullptr;
static size_t g_localBytes = 0;
constexpr size_t kLocalLimit = 16u << 20; // about 7,000 pipelines; past it nothing more is recorded
struct LocalRecord {
  uint32_t magic; // kLocalMagic
  uint32_t type, configVersion, configSize, firstFrameUsed, reserved;
  uint64_t check; // of the config bytes: a record cut short by a power-off is dropped with what follows it
};
static_assert(sizeof(LocalRecord) == 32);
constexpr uint32_t kLocalMagic = 0x31504C52u; // "RLP1"
static std::thread g_pipelineCacheWriterThread;
static std::condition_variable g_pipelineCacheWriterCv;
static std::mutex g_pipelineCacheWriterMutex;
static std::deque<PipelineCacheWrite> g_pipelineCacheWriteQueue;
static bool g_pipelineCacheWriterStop = false;
static int g_sdlVfsRegisterResult = SQLITE_ERROR;

// RL-NX (Stage174): a whole file in one read; false when it is missing or empty
static bool read_file(const char* path, std::vector<uint8_t>& out) {
  SDL_IOStream* io = SDL_IOFromFile(path, "rb");
  if (io == nullptr) return false;
  const Sint64 size = SDL_GetIOSize(io);
  size_t total = 0;
  if (size > 0) {
    out.resize(static_cast<size_t>(size));
    while (total < out.size()) {
      const size_t got = SDL_ReadIO(io, out.data() + total, out.size() - total);
      if (got == 0) break;
      total += got;
    }
  }
  SDL_CloseIO(io);
  return size > 0 && total == out.size();
}

static SdlVfsSqliteFile* sdl_vfs_file(sqlite3_file* file) { return reinterpret_cast<SdlVfsSqliteFile*>(file); }

static sqlite3_vfs* default_vfs(sqlite3_vfs* vfs) { return static_cast<sqlite3_vfs*>(vfs->pAppData); }

static int sdl_vfs_close(sqlite3_file* file) {
  auto* vfsFile = sdl_vfs_file(file);
  delete vfsFile->data;
  vfsFile->data = nullptr;
  return SQLITE_OK;
}

static int sdl_vfs_read(sqlite3_file* file, void* buffer, int amount, sqlite3_int64 offset) {
  auto* vfsFile = sdl_vfs_file(file);
  if (vfsFile->data == nullptr || offset < 0 || amount < 0) {
    return SQLITE_IOERR_READ;
  }
  const size_t size = vfsFile->data->size();
  const size_t have = static_cast<size_t>(offset) < size ? std::min(size - static_cast<size_t>(offset), static_cast<size_t>(amount)) : 0;
  if (have != 0) std::memcpy(buffer, vfsFile->data->data() + offset, have);
  if (have == static_cast<size_t>(amount)) return SQLITE_OK;
  std::memset(static_cast<uint8_t*>(buffer) + have, 0, static_cast<size_t>(amount) - have);
  return SQLITE_IOERR_SHORT_READ;
}

static int sdl_vfs_write(sqlite3_file*, const void*, int, sqlite3_int64) { return SQLITE_READONLY; }

static int sdl_vfs_truncate(sqlite3_file*, sqlite3_int64) { return SQLITE_READONLY; }

static int sdl_vfs_sync(sqlite3_file*, int) { return SQLITE_OK; }

static int sdl_vfs_file_size(sqlite3_file* file, sqlite3_int64* size) {
  auto* vfsFile = sdl_vfs_file(file);
  if (vfsFile->data == nullptr || size == nullptr) {
    return SQLITE_IOERR_FSTAT;
  }
  *size = static_cast<sqlite3_int64>(vfsFile->data->size());
  return SQLITE_OK;
}

static int sdl_vfs_lock(sqlite3_file*, int) { return SQLITE_OK; }

static int sdl_vfs_unlock(sqlite3_file*, int) { return SQLITE_OK; }

static int sdl_vfs_check_reserved_lock(sqlite3_file*, int* reserved) {
  if (reserved != nullptr) {
    *reserved = 0;
  }
  return SQLITE_OK;
}

static int sdl_vfs_file_control(sqlite3_file*, int op, void* arg) {
  switch (op) {
  case SQLITE_FCNTL_LOCKSTATE:
    *static_cast<int*>(arg) = SQLITE_LOCK_NONE;
    return SQLITE_OK;
  case SQLITE_FCNTL_HAS_MOVED:
    *static_cast<int*>(arg) = 0;
    return SQLITE_OK;
  case SQLITE_FCNTL_SIZE_HINT:
    return SQLITE_OK;
  default:
    return SQLITE_NOTFOUND;
  }
}

static int sdl_vfs_sector_size(sqlite3_file*) { return 4096; }

static int sdl_vfs_device_characteristics(sqlite3_file*) {
  return SQLITE_IOCAP_IMMUTABLE | SQLITE_IOCAP_UNDELETABLE_WHEN_OPEN;
}

static constexpr sqlite3_io_methods SdlVfsIoMethods{
    .iVersion = 1,
    .xClose = sdl_vfs_close,
    .xRead = sdl_vfs_read,
    .xWrite = sdl_vfs_write,
    .xTruncate = sdl_vfs_truncate,
    .xSync = sdl_vfs_sync,
    .xFileSize = sdl_vfs_file_size,
    .xLock = sdl_vfs_lock,
    .xUnlock = sdl_vfs_unlock,
    .xCheckReservedLock = sdl_vfs_check_reserved_lock,
    .xFileControl = sdl_vfs_file_control,
    .xSectorSize = sdl_vfs_sector_size,
    .xDeviceCharacteristics = sdl_vfs_device_characteristics,
};

static int sdl_vfs_open(sqlite3_vfs*, sqlite3_filename name, sqlite3_file* file, int flags, int* outFlags) {
  auto* vfsFile = sdl_vfs_file(file);
  vfsFile->base.pMethods = nullptr;
  vfsFile->data = nullptr;

  if (name == nullptr || (flags & SQLITE_OPEN_READWRITE) != 0 || (flags & SQLITE_OPEN_READONLY) == 0) {
    return SQLITE_CANTOPEN;
  }

  auto data = std::make_unique<std::vector<uint8_t>>();
  if (!read_file(name, *data)) {
    return SQLITE_CANTOPEN;
  }
  vfsFile->data = data.release();

  vfsFile->base.pMethods = &SdlVfsIoMethods;
  if (outFlags != nullptr) {
    *outFlags = SQLITE_OPEN_READONLY;
  }
  return SQLITE_OK;
}

static int sdl_vfs_delete(sqlite3_vfs*, const char*, int) { return SQLITE_READONLY; }

static int sdl_vfs_access(sqlite3_vfs*, const char* name, int flags, int* result) {
  if (result == nullptr) {
    return SQLITE_IOERR_ACCESS;
  }
  if (name == nullptr || flags == SQLITE_ACCESS_READWRITE) {
    *result = 0;
    return SQLITE_OK;
  }

  auto* io = SDL_IOFromFile(name, "rb");
  *result = io != nullptr ? 1 : 0;
  if (io != nullptr) {
    SDL_CloseIO(io);
  }
  return SQLITE_OK;
}

static int sdl_vfs_full_pathname(sqlite3_vfs*, const char* name, int outSize, char* out) {
  if (name == nullptr || out == nullptr || outSize <= 0) {
    return SQLITE_CANTOPEN;
  }
  sqlite3_snprintf(outSize, out, "%s", name);
  return SQLITE_OK;
}

static void* sdl_vfs_dl_open(sqlite3_vfs*, const char*) { return nullptr; }

static void sdl_vfs_dl_error(sqlite3_vfs*, int bytes, char* message) {
  if (message != nullptr && bytes > 0) {
    sqlite3_snprintf(bytes, message, "%s", "Dynamic loading is unsupported");
  }
}

static void (*sdl_vfs_dl_sym(sqlite3_vfs*, void*, const char*))(void) { return nullptr; }

static void sdl_vfs_dl_close(sqlite3_vfs*, void*) {}

static int sdl_vfs_randomness(sqlite3_vfs* vfs, int bytes, char* out) {
  if (auto* base = default_vfs(vfs); base != nullptr && base->xRandomness != nullptr) {
    return base->xRandomness(base, bytes, out);
  }
  if (out != nullptr && bytes > 0) {
    std::memset(out, 0, static_cast<size_t>(bytes));
  }
  return bytes;
}

static int sdl_vfs_sleep(sqlite3_vfs* vfs, int microseconds) {
  if (auto* base = default_vfs(vfs); base != nullptr && base->xSleep != nullptr) {
    return base->xSleep(base, microseconds);
  }
  return microseconds;
}

static int sdl_vfs_current_time(sqlite3_vfs* vfs, double* time) {
  if (auto* base = default_vfs(vfs); base != nullptr && base->xCurrentTime != nullptr) {
    return base->xCurrentTime(base, time);
  }
  if (time != nullptr) {
    *time = 2440587.5;
  }
  return SQLITE_OK;
}

static int sdl_vfs_get_last_error(sqlite3_vfs*, int, char*) { return SQLITE_OK; }

static bool register_sdl_vfs() {
  static std::once_flag registerOnce;
  std::call_once(registerOnce, [] {
    auto* baseVfs = sqlite3_vfs_find(nullptr);
    static sqlite3_vfs sdlVfs{
        .iVersion = 1,
        .szOsFile = static_cast<int>(sizeof(SdlVfsSqliteFile)),
        .mxPathname = 4096,
        .pNext = nullptr,
        .zName = SdlVfsName,
        .pAppData = baseVfs,
        .xOpen = sdl_vfs_open,
        .xDelete = sdl_vfs_delete,
        .xAccess = sdl_vfs_access,
        .xFullPathname = sdl_vfs_full_pathname,
        .xDlOpen = sdl_vfs_dl_open,
        .xDlError = sdl_vfs_dl_error,
        .xDlSym = sdl_vfs_dl_sym,
        .xDlClose = sdl_vfs_dl_close,
        .xRandomness = sdl_vfs_randomness,
        .xSleep = sdl_vfs_sleep,
        .xCurrentTime = sdl_vfs_current_time,
        .xGetLastError = sdl_vfs_get_last_error,
    };
    g_sdlVfsRegisterResult = sqlite3_vfs_register(&sdlVfs, 0);
  });
  return g_sdlVfsRegisterResult == SQLITE_OK;
}

#if defined(__cpp_lib_atomic_ref)
static std::atomic_ref queuedPipelines{detail::resources().stats.queuedPipelines};
static std::atomic_ref createdPipelines{detail::resources().stats.createdPipelines};
#else
struct AtomicStatRef {
  uint32_t& ref;
  uint32_t operator++() { return __atomic_add_fetch(&ref, 1, __ATOMIC_RELAXED); }
  uint32_t operator--() { return __atomic_sub_fetch(&ref, 1, __ATOMIC_RELAXED); }
  uint32_t operator++(int) { return __atomic_fetch_add(&ref, 1, __ATOMIC_RELAXED); }
  uint32_t operator--(int) { return __atomic_fetch_sub(&ref, 1, __ATOMIC_RELAXED); }
  uint32_t operator+=(uint32_t val) { return __atomic_add_fetch(&ref, val, __ATOMIC_RELAXED); }
  uint32_t operator=(uint32_t val) {
    __atomic_store_n(&ref, val, __ATOMIC_RELAXED);
    return val;
  }
};
static AtomicStatRef queuedPipelines{detail::resources().stats.queuedPipelines};
static AtomicStatRef createdPipelines{detail::resources().stats.createdPipelines};
#endif

template <typename PipelineConfig>
static PipelineCacheWrite make_pipeline_cache_write(ShaderType type, PipelineRef hash, const PipelineConfig& config,
                                                    uint32_t firstFrameUsed) {
  static_assert(std::has_unique_object_representations_v<PipelineConfig>);

  PipelineCacheWrite write{
      .type = type,
      .hash = hash,
      .configVersion = config.version,
      .config = ByteBuffer(sizeof(config)),
      .firstFrameUsed = firstFrameUsed,
  };
  std::memcpy(write.config.data(), &config, sizeof(config));
  return write;
}

static void enqueue_pipeline_cache_write(PipelineCacheWrite write) {
  if (g_localFile == nullptr) {
    return;
  }

  {
    std::lock_guard lock{g_pipelineCacheWriterMutex};
    g_pipelineCacheWriteQueue.emplace_back(std::move(write));
  }
  g_pipelineCacheWriterCv.notify_one();
}

template <typename Queue>
static auto find_pending_pipeline(Queue& queue, PipelineRef hash) {
  return std::find_if(queue.begin(), queue.end(), [=](const PendingPipeline& pending) { return pending.hash == hash; });
}

enum class PipelinePriority {
  Background, // cache warmup
  Normal,     // async skip draw
  Blocking,   // block until compiled
};

static void promote_pending_pipeline(PipelineRef hash, PipelinePriority priority) {
  if (priority == PipelinePriority::Background) {
    return;
  }

  auto backgroundIt = find_pending_pipeline(g_backgroundPipelineQueue, hash);
  if (backgroundIt == g_backgroundPipelineQueue.end()) {
    return;
  }
  if (priority == PipelinePriority::Blocking) {
    g_pipelineQueue.emplace_front(std::move(*backgroundIt));
  } else {
    g_pipelineQueue.emplace_back(std::move(*backgroundIt));
  }
  g_backgroundPipelineQueue.erase(backgroundIt);
}

static std::optional<PendingPipeline> take_pending_pipeline(PipelineRef hash) {
  auto priorityIt = find_pending_pipeline(g_pipelineQueue, hash);
  if (priorityIt != g_pipelineQueue.end()) {
    PendingPipeline pending = std::move(*priorityIt);
    g_pipelineQueue.erase(priorityIt);
    g_pendingPipelines.erase(hash);
    return pending;
  }

  auto backgroundIt = find_pending_pipeline(g_backgroundPipelineQueue, hash);
  if (backgroundIt != g_backgroundPipelineQueue.end()) {
    PendingPipeline pending = std::move(*backgroundIt);
    g_backgroundPipelineQueue.erase(backgroundIt);
    g_pendingPipelines.erase(hash);
    return pending;
  }

  return std::nullopt;
}

static void notify_pipeline_ready(bool queued, uint32_t pipelineCount) {
  createdPipelines += pipelineCount;
  if (queued && --queuedPipelines == 0 && g_gpuCachePrunePending.exchange(false, std::memory_order_acq_rel)) {
    // Prune GPU cache entries after fully loading the pipeline cache.
    webgpu::cache_prune();
  }
  g_pipelineReadyCv.notify_all();
}

template <typename Config>
static void remember_pipeline_config_hashed(ShaderType type, const Config& config, HashType cacheKey,
                                            uint32_t firstFrameUsed, bool persist) {
  // RL-NX (Stage120/124): Lock-free lazy TLS cache skips g_pipelineMutex on already-recorded configs (FIFO thread).
  struct KnownSlot {
    HashType key = 0;
    uint32_t epoch = 0;
  };
  constexpr size_t kKnownCacheSize = 1024;
  thread_local std::unique_ptr<KnownSlot[]> tlsKnown;
  const uint32_t ep = g_pipelineClearEpoch.load(std::memory_order_acquire);
  if (!tlsKnown) [[unlikely]] {
    tlsKnown = std::make_unique<KnownSlot[]>(kKnownCacheSize);
  }
  const size_t idx = (cacheKey ^ (cacheKey >> 13) ^ (cacheKey >> 27)) & (kKnownCacheSize - 1);
  if (tlsKnown[idx].key == cacheKey && tlsKnown[idx].epoch == ep) [[likely]] {
    return;
  }
  bool changed = false;
  uint32_t epNow = 0;
  {
    std::lock_guard lock{g_pipelineMutex};
    auto [it, inserted] = g_knownPipelines.try_emplace(cacheKey, KnownPipeline{type, config, firstFrameUsed});
    changed = inserted; // RL-NX (Stage174): an earlier first use alone is not worth a card write in the middle of a game
    it->second.firstFrameUsed = std::min(it->second.firstFrameUsed, firstFrameUsed);
    epNow = g_pipelineClearEpoch.load(std::memory_order_relaxed);
  }
  tlsKnown[idx] = KnownSlot{cacheKey, epNow};
  if (persist && changed) {
    enqueue_pipeline_cache_write(make_pipeline_cache_write(type, cacheKey, config, firstFrameUsed));
  }
}

template <typename Config>
static void remember_pipeline_config(ShaderType type, const Config& config, uint32_t firstFrameUsed, bool persist) {
  remember_pipeline_config_hashed(type, config, xxh3_hash(config, static_cast<HashType>(type)), firstFrameUsed, persist);
}

static PipelineRef find_pipeline_impl(PipelineRef runtimeKey, NewPipelineCallback&& cb,
                                      PipelinePriority priority = PipelinePriority::Normal) {
  ZoneScoped;

  // RL-NX (Stage120): Lock-free lazy TLS cache skips g_pipelineMutex when runtimeKey is already compiled (FIFO thread).
  struct ReadySlot {
    PipelineRef key = 0;
    uint32_t epoch = 0;
  };
  constexpr size_t kReadyCacheSize = 1024;
  thread_local std::unique_ptr<ReadySlot[]> tlsReady;
  const uint32_t ep = g_pipelineClearEpoch.load(std::memory_order_acquire);
  if (!tlsReady) [[unlikely]] {
    tlsReady = std::make_unique<ReadySlot[]>(kReadyCacheSize);
  }
  const size_t readyIdx = (runtimeKey ^ (runtimeKey >> 13) ^ (runtimeKey >> 27)) & (kReadyCacheSize - 1);
  if (tlsReady[readyIdx].key == runtimeKey && tlsReady[readyIdx].epoch == ep) [[likely]] {
    return runtimeKey;
  }

  const bool blocking = priority == PipelinePriority::Blocking;
  bool notifyWorker = false;
  bool pipelineReady = false;
  bool createdPipeline = false;
  uint32_t pipelineCount = 0;
  bool queued = false;
  {
    std::scoped_lock guard{g_pipelineMutex};
    auto pipelineIt = g_pipelines.find(runtimeKey);
    if (pipelineIt != g_pipelines.end()) {
      pipelineReady = true;
      tlsReady[readyIdx] = ReadySlot{runtimeKey, g_pipelineClearEpoch.load(std::memory_order_relaxed)}; // RL-NX (Stage120)
    } else if (g_pendingPipelines.contains(runtimeKey)) {
      if (blocking && !g_hasPipelineThread) {
        auto pending = take_pending_pipeline(runtimeKey);
        if (pending) {
          auto result = pending->create();
          pipelineCount = result.pipeline_count();
          g_pipelines.try_emplace(runtimeKey, std::move(result));
          pipelineReady = true;
          g_pipelinesPerFrame += std::max(1u, pipelineCount);
          createdPipeline = true;
          queued = true;
        }
      } else {
        promote_pending_pipeline(runtimeKey, priority);
        notifyWorker = priority != PipelinePriority::Background;
      }
    } else if (!g_hasPipelineThread && (blocking || g_pipelinesPerFrame < BuildPipelinesPerFrame)) {
      auto result = cb();
      pipelineCount = result.pipeline_count();
      g_pipelines.try_emplace(runtimeKey, std::move(result));
      pipelineReady = true;
      g_pipelinesPerFrame += std::max(1u, pipelineCount);
      createdPipeline = true;
    } else {
      PendingPipeline pending{
          .hash = runtimeKey,
          .create = std::move(cb),
      };
      switch (priority) {
      case PipelinePriority::Background:
        g_backgroundPipelineQueue.emplace_back(std::move(pending));
        break;
      case PipelinePriority::Normal:
        g_pipelineQueue.emplace_back(std::move(pending));
        break;
      case PipelinePriority::Blocking:
        g_pipelineQueue.emplace_front(std::move(pending));
        break;
      }
      g_pendingPipelines.insert(runtimeKey);
      ++queuedPipelines;
      notifyWorker = true;
    }
  }

  if (createdPipeline) {
    notify_pipeline_ready(queued, pipelineCount);
  }

  if (notifyWorker) {
    g_pipelineQueueCv.notify_one();
  }

  if (blocking && !pipelineReady) {
    std::unique_lock lock{g_pipelineMutex};
    g_pipelineReadyCv.wait(lock, [=] { return g_pipelines.contains(runtimeKey) || g_pipelineThreadEnd; });
  }
  return runtimeKey;
}

// RL-NX (Stage165): Unified 4 KB (256-entry) TLS ready-pipeline cache shared by resolve_pipeline_hashed()
// and pipeline_ready() (cuts 32 KB -> 4 KB L1D footprint so pipeline_ready() hits the cache line just warmed).
struct TlsPipeReadySlot {
  PipelineRef key = 0;
  uint32_t epoch = 0;
};
constexpr size_t kTlsPipeReadySize = 256;
static thread_local TlsPipeReadySlot s_tlsPipeReady[kTlsPipeReadySize]{};

// RL-NX (Stage124/165): Pre-hashed overload eliminates duplicate 2.2 KB XXH3_hashLong in find_pipeline().
static PipelineRef resolve_pipeline_hashed(const gx::PipelineConfig& config, HashType configHash,
                                           const RenderTargetLayout& layout, PipelinePriority priority) {
  const auto runtimeKey = xxh3_hash(layout.key, configHash);
  const uint32_t ep = g_pipelineClearEpoch.load(std::memory_order_acquire);
  const size_t slotIdx = (runtimeKey ^ (runtimeKey >> 13) ^ (runtimeKey >> 27)) & (kTlsPipeReadySize - 1);
  if (s_tlsPipeReady[slotIdx].key == runtimeKey && s_tlsPipeReady[slotIdx].epoch == ep) [[likely]] {
    return runtimeKey;
  }
  // RL-NX (Stage101): fast-path cache check avoids heap-allocating std::function on 99.99% of draws.
  {
    std::lock_guard lock{g_pipelineMutex};
    const auto it = g_pipelines.find(runtimeKey);
    if (it != g_pipelines.end() && it->second.main) {
      s_tlsPipeReady[slotIdx] = TlsPipeReadySlot{runtimeKey, g_pipelineClearEpoch.load(std::memory_order_relaxed)};
      return runtimeKey;
    }
    if (it != g_pipelines.end()) {
      return runtimeKey;
    }
  }
  return find_pipeline_impl(runtimeKey, [config, layout] { return create_pipeline(config, layout); }, priority);
}

static PipelineRef resolve_pipeline(ShaderType type, const gx::PipelineConfig& config, const RenderTargetLayout& layout,
                                    PipelinePriority priority) {
  return resolve_pipeline_hashed(config, xxh3_hash(config, static_cast<HashType>(type)), layout, priority);
}

static PipelineRef resolve_pipeline(ShaderType type, const clear::PipelineConfig& config,
                                    const RenderTargetLayout& layout, PipelinePriority priority) {
  const auto runtimeKey = xxh3_hash(layout.key, xxh3_hash(config, static_cast<HashType>(type)));
  return find_pipeline_impl(
      runtimeKey, [config, layout] { return CompiledPipeline{.main = create_pipeline(config, layout)}; }, priority);
}

#ifdef AURORA_ENABLE_RMLUI
static PipelineRef resolve_pipeline(ShaderType type, const rmlui::PipelineConfig& config, const RenderTargetLayout&,
                                    PipelinePriority priority) {
  return find_pipeline_impl(
      xxh3_hash(config, static_cast<HashType>(type)),
      [config] { return CompiledPipeline{.main = rmlui::create_pipeline(config)}; }, priority);
}
#endif

static std::string pipeline_cache_seed_path() {
  if (g_config.resourcesPath == nullptr || g_config.resourcesPath[0] == '\0') {
#ifdef __SWITCH__
    // RL-NX (Stage133): Prefer extracted cache/seed/initial_pipeline_cache.db (from initial_cache.bin),
    // falling back to loose root initial_pipeline_cache.db next to the NRO.
    if (FILE* sf = std::fopen("sdmc:/switch/RogueLeader-NX/cache/seed/initial_pipeline_cache.db", "rb")) {
      std::fclose(sf);
      return "sdmc:/switch/RogueLeader-NX/cache/seed/initial_pipeline_cache.db";
    }
    if (FILE* sf2 = std::fopen("sdmc:/switch/RogueLeader-NX/initial_pipeline_cache.db", "rb")) {
      std::fclose(sf2);
      return "sdmc:/switch/RogueLeader-NX/initial_pipeline_cache.db";
    }
#endif
    return InitialPipelineCacheName;
  }

  std::string path{g_config.resourcesPath};
  if (path.back() != '/' && path.back() != '\\') {
    path += '/';
  }
  path += InitialPipelineCacheName;
  return path;
}

static sqlite3* open_pipeline_cache_seed_db(const std::string& path) {
  if (!register_sdl_vfs()) {
    Log.warn("Failed to register SDL pipeline cache seed VFS");
    return nullptr;
  }

  sqlite3* seedDb = nullptr;
  const auto ret = sqlite3_open_v2(path.c_str(), &seedDb, SQLITE_OPEN_READONLY | SQLITE_OPEN_PRIVATECACHE, SdlVfsName);
  if (ret != SQLITE_OK) {
    if (seedDb != nullptr) {
      sqlite3_close(seedDb);
    }
    Log.info("No bundled initial pipeline cache found at '{}'", path);
    return nullptr;
  }

  bool schemaMatch = false;
  const auto schemaQuery = fmt::format("SELECT 1 FROM aurora_schema WHERE value = {}", PipelineCacheSchema);
  const auto schemaRet =
      sqlite::exec(seedDb, schemaQuery.c_str(), [&schemaMatch](int, char**, char**) { schemaMatch = true; });
  if (schemaRet != SQLITE_OK) {
    Log.warn("Failed to read bundled pipeline cache schema from '{}': {}", path, sqlite3_errmsg(seedDb));
    sqlite3_close(seedDb);
    return nullptr;
  }
  if (!schemaMatch) {
    Log.warn("Bundled pipeline cache '{}' does not use schema version {}", path, PipelineCacheSchema);
    sqlite3_close(seedDb);
    return nullptr;
  }

  return seedDb;
}

// RL-NX (Stage174): one stored pipeline into the list of known ones; false when this build cannot use it
template <typename PipelineConfig>
static bool accept_stored_config(ShaderType type, uint32_t wantedVersion, const uint8_t* blob, size_t size, uint32_t firstFrameUsed) {
  if (blob == nullptr || size != sizeof(PipelineConfig)) {
    return false;
  }
  PipelineConfig config;
  std::memcpy(&config, blob, sizeof(config));
  if (config.version != wantedVersion) {
    return false;
  }
  if constexpr (std::is_same_v<PipelineConfig, gx::PipelineConfig>) {
    // RL-NX: Old/incomplete cached texgens can name GX_MAX_TEXGENSRC (21). Live draws rebuild valid configs.
    if (!gx::cached_pipeline_config_valid(config)) {
      return false;
    }
    // rows stored before normalization: the same shaders under the keys draws now use
    gx::normalize_pipeline_config(config);
    // ubershaders off (AuroraSetUberShaders(0) before initializing): the uber pipelines stored
    // while they were on are not built either - each is derived again from the cached configs
    // below once they are back on, so the rows are only skipped, not lost
    if (gx::g_uberMode == gx::UberMode::Off && gx::is_uber_config(config)) {
      return false;
    }
    // and each one's uber pipeline (its fixed-function state), built with the rest at startup
    if (gx::g_uberMode != gx::UberMode::Off && !gx::is_uber_config(config)) {
      remember_pipeline_config(type, gx::uber_pipeline_config(config), firstFrameUsed, false);
    }
  }
  remember_pipeline_config(type, config, firstFrameUsed, false);
  return true;
}

static bool accept_stored(uint32_t type, uint32_t version, const uint8_t* blob, size_t size, uint32_t firstFrameUsed) {
  if (type == underlying(ShaderType::GX) && version == gx::GXPipelineConfigVersion) {
    return accept_stored_config<gx::PipelineConfig>(ShaderType::GX, version, blob, size, firstFrameUsed);
  }
  if (type == underlying(ShaderType::Clear) && version == clear::ClearPipelineConfigVersion) {
    return accept_stored_config<clear::PipelineConfig>(ShaderType::Clear, version, blob, size, firstFrameUsed);
  }
#ifdef AURORA_ENABLE_RMLUI
  if (type == underlying(ShaderType::Rml) && version == rmlui::RmlPipelineConfigVersion) {
    return accept_stored_config<rmlui::PipelineConfig>(ShaderType::Rml, version, blob, size, firstFrameUsed);
  }
#endif
  return false;
}

// The bundled list, straight from its file in memory. Returns how many pipelines this build can use.
static size_t load_bundled_pipelines() {
  const auto seedPath = pipeline_cache_seed_path();
  sqlite3* seedDb = open_pipeline_cache_seed_db(seedPath);
  if (seedDb == nullptr) {
    return 0;
  }
  sqlite3_stmt* stmt = nullptr;
  size_t accepted = 0, skipped = 0;
  auto ret = sqlite3_prepare_v3(seedDb, "SELECT type, config_version, config, first_frame_used FROM pipeline_cache", -1, 0,
                                &stmt, nullptr);
  if (ret == SQLITE_OK) {
    while ((ret = sqlite3_step(stmt)) == SQLITE_ROW) {
      const auto firstFrame = sqlite3_column_int64(stmt, 3);
      const auto* blob = static_cast<const uint8_t*>(sqlite3_column_blob(stmt, 2));
      const bool usable = firstFrame >= 0 && firstFrame <= std::numeric_limits<uint32_t>::max() &&
                          accept_stored(static_cast<uint32_t>(sqlite3_column_int(stmt, 0)),
                                        static_cast<uint32_t>(sqlite3_column_int(stmt, 1)), blob,
                                        static_cast<size_t>(sqlite3_column_bytes(stmt, 2)), static_cast<uint32_t>(firstFrame));
      ++(usable ? accepted : skipped);
#ifdef __SWITCH__
      if (((accepted + skipped) & 511) == 0) {
        rlBootProgress(0.80f + 0.10f * std::min(1.0f, static_cast<float>(accepted + skipped) / 7000.0f), "PREPARING GRAPHICS");
      }
#endif
    }
  }
  if (ret != SQLITE_DONE) {
    Log.warn("Failed to read the bundled pipeline list '{}': {}", seedPath, sqlite3_errmsg(seedDb));
  }
  sqlite3_finalize(stmt);
  sqlite3_close(seedDb);
  Log.info("Bundled pipeline list '{}': {} pipelines, {} not usable by this build", seedPath, accepted, skipped);
  return accepted;
}

// The pipelines this machine met itself. Opens the file for appending, after its last complete record.
static size_t load_local_pipelines() {
  const auto path = io::fs_path_to_string(io::fs_path_from_string(g_config.cachePath) / "pipelines_local.bin");
  std::vector<uint8_t> data;
  size_t good = 0, accepted = 0, records = 0;
  if (read_file(path.c_str(), data)) {
    while (data.size() - good >= sizeof(LocalRecord)) {
      LocalRecord r;
      std::memcpy(&r, data.data() + good, sizeof(r));
      if (r.magic != kLocalMagic || r.configSize > data.size() - good - sizeof(r)) {
        break;
      }
      const uint8_t* blob = data.data() + good + sizeof(r);
      if (xxh3_hash_s(blob, r.configSize, r.type) != r.check) {
        break;
      }
      ++records;
      accepted += accept_stored(r.type, r.configVersion, blob, r.configSize, r.firstFrameUsed);
      good += sizeof(r) + r.configSize;
    }
  }
  if (good == data.size()) {
    g_localFile = std::fopen(path.c_str(), "ab");
  } else {
    // a damaged tail: write the good part again and go on after it
    Log.warn("Pipeline list '{}': {} of {} bytes readable, the rest is dropped", path, good, data.size());
    g_localFile = std::fopen(path.c_str(), "wb");
    if (g_localFile != nullptr && good != 0 && std::fwrite(data.data(), 1, good, g_localFile) != good) {
      std::fclose(g_localFile);
      g_localFile = nullptr;
    }
  }
  g_localBytes = good;
  if (g_localFile == nullptr) {
    Log.warn("Cannot write the pipeline list '{}'; new pipelines are not remembered", path);
  }
  Log.info("Local pipeline list '{}': {} records, {} usable", path, records, accepted);
  return accepted;
}

static bool append_local_pipeline(const PipelineCacheWrite& write) {
  const LocalRecord r{kLocalMagic,          static_cast<uint32_t>(underlying(write.type)),
                      write.configVersion,  static_cast<uint32_t>(write.config.size()),
                      write.firstFrameUsed, 0,
                      xxh3_hash_s(write.config.data(), write.config.size(), static_cast<HashType>(write.type))};
  if (g_localBytes + sizeof(r) + write.config.size() > kLocalLimit) {
    return true; // full: keep what is there
  }
  if (std::fwrite(&r, 1, sizeof(r), g_localFile) != sizeof(r) ||
      std::fwrite(write.config.data(), 1, write.config.size(), g_localFile) != write.config.size()) {
    return false;
  }
  g_localBytes += sizeof(r) + write.config.size();
  return true;
}

static void pipeline_cache_writer() {
#ifdef TRACY_ENABLE
  tracy::SetThreadName("Pipeline cache writer thread");
#endif

  while (true) {
    std::deque<PipelineCacheWrite> batch;
    {
      std::unique_lock lock{g_pipelineCacheWriterMutex};
      g_pipelineCacheWriterCv.wait(lock,
                                   [] { return g_pipelineCacheWriterStop || !g_pipelineCacheWriteQueue.empty(); });
      if (g_pipelineCacheWriterStop && g_pipelineCacheWriteQueue.empty()) {
        return;
      }
      batch.swap(g_pipelineCacheWriteQueue);
    }

    // RL-NX (Stage174): one append and one flush per batch
    bool ok = true;
    for (const auto& write : batch) {
      ok = ok && append_local_pipeline(write);
    }
    if (!ok || std::fflush(g_localFile) != 0) {
      Log.warn("Writing the local pipeline list failed; new pipelines are not remembered any more");
      // the file stays open (the queueing side tests the pointer); drain and ignore from here on
      std::unique_lock lock{g_pipelineCacheWriterMutex};
      while (!g_pipelineCacheWriterStop) {
        g_pipelineCacheWriteQueue.clear();
        g_pipelineCacheWriterCv.wait(lock);
      }
      return;
    }
#ifdef __SWITCH__
#ifdef _WIN32
    _commit(_fileno(g_localFile)); // the PC test program
#else
    fsync(fileno(g_localFile));
#endif
#endif
  }
}

static void pipeline_worker() {
#ifdef TRACY_ENABLE
  tracy::SetThreadName("Pipeline compilation thread");
#endif

  while (g_hasPipelineThread || g_pipelinesPerFrame < BuildPipelinesPerFrame) {
    PendingPipeline pending;
    {
      std::unique_lock lock{g_pipelineMutex};
      if (g_hasPipelineThread) {
        // (always the predicate: with several workers another may have taken what was left)
        g_pipelineQueueCv.wait(lock, [] {
          return !g_pipelineQueue.empty() || !g_backgroundPipelineQueue.empty() || g_pipelineThreadEnd;
        });
      } else if (g_pipelineQueue.empty() && g_backgroundPipelineQueue.empty()) {
        return;
      }
      if (g_pipelineThreadEnd) {
        break;
      }
      auto& source = !g_pipelineQueue.empty() ? g_pipelineQueue : g_backgroundPipelineQueue;
      pending = std::move(source.front());
      source.pop_front();
    }
    auto result = pending.create();
    const auto pipelineCount = result.pipeline_count();
    {
      std::lock_guard lock{g_pipelineMutex};
      g_pipelines.try_emplace(pending.hash, std::move(result));
      g_pendingPipelines.erase(pending.hash);
    }
    if (!g_hasPipelineThread) {
      g_pipelinesPerFrame += std::max(1u, pipelineCount);
    }
    notify_pipeline_ready(true, pipelineCount);
  }
}

static size_t load_pipeline_cache() {
  const size_t bundled = load_bundled_pipelines();
  return bundled + load_local_pipelines();
}

static void start_pipeline_cache_writer() {
  if (g_localFile == nullptr) {
    return;
  }

  g_pipelineCacheWriterStop = false;
  g_pipelineCacheWriterThread = std::thread(pipeline_cache_writer);
}

static void stop_pipeline_cache_writer() {
  if (g_pipelineCacheWriterThread.joinable()) {
    {
      std::lock_guard lock{g_pipelineCacheWriterMutex};
      g_pipelineCacheWriterStop = true;
    }
    g_pipelineCacheWriterCv.notify_one();
    g_pipelineCacheWriterThread.join();
  } else {
    g_pipelineCacheWriterStop = false;
  }

  g_pipelineCacheWriteQueue.clear();
}

PipelineRef find_pipeline(const clear::PipelineConfig& config, const RenderTargetLayout& layout, bool blocking) {
  const auto configHash = xxh3_hash(config, static_cast<HashType>(ShaderType::Clear));
  remember_pipeline_config_hashed(ShaderType::Clear, config, configHash, current_frame(), true);
  return resolve_pipeline(ShaderType::Clear, config, layout,
                          blocking ? PipelinePriority::Blocking : PipelinePriority::Normal);
}

PipelineRef find_pipeline(const gx::PipelineConfig& config, const RenderTargetLayout& layout, bool blocking) {
  // RL-NX (Stage124): Hash 2.2 KB PipelineConfig once and reuse for both remember + resolve (cuts XXH3_hashLong 50%).
  const auto configHash = xxh3_hash(config, static_cast<HashType>(ShaderType::GX));
  remember_pipeline_config_hashed(ShaderType::GX, config, configHash, current_frame(), true);
  return resolve_pipeline_hashed(config, configHash, layout,
                                 blocking ? PipelinePriority::Blocking : PipelinePriority::Normal);
}

#ifdef AURORA_ENABLE_RMLUI
PipelineRef find_pipeline(const rmlui::PipelineConfig& config) {
  const auto configHash = xxh3_hash(config, static_cast<HashType>(ShaderType::Rml));
  remember_pipeline_config_hashed(ShaderType::Rml, config, configHash, 0, true);
  return resolve_pipeline(ShaderType::Rml, config, {}, PipelinePriority::Blocking);
}
#endif

void rebuild_pipeline_cache() {
  ZoneScoped;
  const auto scene = scene_render_target_layout();
  auto offscreen = scene;
  offscreen.colorAttachmentCount = 1;
  offscreen.sampleCount = 1;
  detail::finalize_render_target_layout(offscreen);
  g_pipelineLayoutKey = scene.key;

  std::vector<KnownPipeline> known;
  {
    std::lock_guard lock{g_pipelineMutex};
    known.reserve(g_knownPipelines.size());
    for (const auto& pipeline : g_knownPipelines | std::views::values) {
      known.push_back(pipeline);
    }
  }
  std::ranges::sort(known, {}, &KnownPipeline::firstFrameUsed);
  for (const auto& pipeline : known) {
    std::visit(
        [&](const auto& config) {
          resolve_pipeline(pipeline.type, config, scene, PipelinePriority::Background);
          if (offscreen.key != scene.key) {
            resolve_pipeline(pipeline.type, config, offscreen, PipelinePriority::Background);
          }
        },
        pipeline.config);
  }
}

void initialize_pipeline_cache() {
  g_pipelineCacheWriterStop = false;
  g_pipelineThreadEnd = false;
  g_gpuCachePrunePending = false;

  if (webgpu::g_backendType == wgpu::BackendType::WebGPU) {
    g_hasPipelineThread = false;
  } else {
    g_hasPipelineThread = true;
    const unsigned cores = std::max(1u, std::thread::hardware_concurrency());
    const unsigned workers = std::clamp(cores / 2, 1u, 8u);
    for (unsigned i = 0; i < workers; ++i) {
      g_pipelineThreads.emplace_back(pipeline_worker);
    }
  }

  const size_t loadedCount = load_pipeline_cache();
  rebuild_pipeline_cache();
  if (loadedCount > 0) {
    g_gpuCachePrunePending = true;
  }

  start_pipeline_cache_writer();
#ifdef __SWITCH__
  rlBootProgress(0.95f, "STARTING THE GAME"); // RL-NX (Stage174)
#endif
}

void shutdown_pipeline_cache() {
  if (g_hasPipelineThread) {
    g_pipelineThreadEnd = true;
    g_pipelineQueueCv.notify_all();
    g_pipelineReadyCv.notify_all();
    for (auto& thread : g_pipelineThreads) {
      thread.join();
    }
    g_pipelineThreads.clear();
  }
  g_hasPipelineThread = false;

  stop_pipeline_cache_writer();
  if (g_localFile != nullptr) { // RL-NX (Stage174)
    std::fclose(g_localFile);
    g_localFile = nullptr;
  }
  g_pipelinesPerFrame = 0;
  g_gpuCachePrunePending = false;
  g_pipelines.clear();
  g_knownPipelines.clear();
  g_pipelineClearEpoch.fetch_add(1, std::memory_order_release); // RL-NX (Stage120)
  g_pipelineLayoutKey.reset();
  g_pipelineQueue.clear();
  g_backgroundPipelineQueue.clear();
  g_pendingPipelines.clear();

  queuedPipelines = 0;
  createdPipelines = 0;
}

void begin_pipeline_frame() {
  if (!g_hasPipelineThread) {
    g_pipelinesPerFrame = 0;
  }
  if (g_pipelineLayoutKey != scene_render_target_layout().key) {
    rebuild_pipeline_cache();
  }
}

void end_pipeline_frame() {
  if (!g_hasPipelineThread) {
    pipeline_worker();
  }
}

// RL-NX (Stage124/165): Shares 4 KB s_tlsPipeReady with resolve_pipeline_hashed() (L1D hit on Core 0).
uint32_t pipeline_epoch() noexcept { return g_pipelineClearEpoch.load(std::memory_order_acquire); } // RL-NX (Stage175)

bool pipeline_ready(PipelineRef ref) {
  const uint32_t ep = g_pipelineClearEpoch.load(std::memory_order_acquire);
  const size_t idx = (ref ^ (ref >> 13) ^ (ref >> 27)) & (kTlsPipeReadySize - 1);
  if (s_tlsPipeReady[idx].key == ref && s_tlsPipeReady[idx].epoch == ep) [[likely]] {
    return true;
  }
  bool ready = false;
  uint32_t epNow = 0;
  {
    std::lock_guard guard{g_pipelineMutex};
    const auto it = g_pipelines.find(ref);
    ready = (it != g_pipelines.end() && it->second.main);
    epNow = g_pipelineClearEpoch.load(std::memory_order_relaxed);
  }
  if (ready) {
    s_tlsPipeReady[idx] = TlsPipeReadySlot{ref, epNow};
  }
  return ready;
}

// RL-NX (Stage120/124): Lock-free lazy TLS cache in get_pipeline_raw eliminates g_pipelineMutex AND per-draw refcount churn.
const CompiledPipeline* get_pipeline_raw(PipelineRef ref) {
  struct PipeSlot {
    PipelineRef ref = 0;
    CompiledPipeline pipe;
    uint32_t epoch = 0;
  };
  constexpr size_t kPipeCacheSize = 1024;
  thread_local std::unique_ptr<PipeSlot[]> tlsPipes;
  thread_local uint32_t tlsEpoch = 0;
  const uint32_t ep = g_pipelineClearEpoch.load(std::memory_order_acquire);
  if (!tlsPipes) [[unlikely]] {
    tlsPipes = std::make_unique<PipeSlot[]>(kPipeCacheSize);
    tlsEpoch = ep;
  } else if (tlsEpoch != ep) [[unlikely]] {
    for (size_t i = 0; i < kPipeCacheSize; ++i) {
      tlsPipes[i] = PipeSlot{};
    }
    tlsEpoch = ep;
  }
  const size_t idx = (ref ^ (ref >> 13) ^ (ref >> 27)) & (kPipeCacheSize - 1);
  PipeSlot& slot = tlsPipes[idx];
  if (slot.ref == ref && slot.epoch == ep && slot.pipe.main) [[likely]] {
    return &slot.pipe;
  }
  CompiledPipeline fetched;
  uint32_t epNow = 0;
  {
    std::lock_guard guard{g_pipelineMutex};
    const auto it = g_pipelines.find(ref);
    if (it == g_pipelines.end() || !it->second.main) {
      return nullptr;
    }
    fetched = it->second;
    epNow = g_pipelineClearEpoch.load(std::memory_order_relaxed);
  }
  if (epNow == tlsEpoch) {
    slot.ref = ref;
    slot.pipe = std::move(fetched);
    slot.epoch = epNow;
    return &slot.pipe;
  }
  // Epoch changed mid-fetch: stash in slot anyway with current epoch on next call, or fallback via static TLS.
  thread_local CompiledPipeline tlsFallback;
  tlsFallback = std::move(fetched);
  return &tlsFallback;
}

bool get_pipeline(PipelineRef ref, CompiledPipeline& pipeline) {
  if (const CompiledPipeline* p = get_pipeline_raw(ref)) [[likely]] {
    pipeline = *p;
    return true;
  }
  return false;
}

} // namespace aurora::gfx
