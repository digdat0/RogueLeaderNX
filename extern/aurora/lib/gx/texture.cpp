#include "texture.hpp"

#include "../gfx/lru_cache.hpp"
#include "../gfx/recording.hpp"
#include "../gfx/tex_copy_conv.hpp"
#include "../gfx/tex_palette_conv.hpp"
#include "../gfx/texture_convert.hpp"
#include "../gfx/texture_replacement.hpp"
#include "shader_info.hpp"
#include "stage136.h" // RL-NX (Stage147): STAGE 142 package switch.

#include <absl/container/flat_hash_map.h>
#include <absl/container/flat_hash_set.h>
#include <tracy/Tracy.hpp>
#include <xxhash.h>

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <optional>
#include <utility>
#include <vector>

#ifdef AURORA_GFX_DEKO3D
extern "C" int rlnxTakeLowImageMemory(); // RL-NX (Stage171): switch/deko/memory.cpp
extern "C" void rlnxLiveObjects(uint64_t out[3]); // RL-NX (Stage171): dk_objects.cpp
extern "C" void rlnxLogLiveImages();
namespace aurora::gx { uint32_t take_fallback_group_uses() noexcept; } // RL-NX (Stage171): gx.cpp
#endif

namespace aurora::gx {
namespace {
constexpr Module Log{"aurora::gx::texture"};

struct DynamicPaletteKey {
  const void* sourceIdentity = nullptr;
  u32 width = 0;
  u32 height = 0;
  u32 format = 0;

  bool operator==(const DynamicPaletteKey& rhs) const = default;
  template <typename H>
  friend H AbslHashValue(H h, const DynamicPaletteKey& key) {
    return H::combine(std::move(h), key.sourceIdentity, key.width, key.height, key.format);
  }
};

struct DynamicPaletteEntry {
  gfx::TextureHandle handle;
  u32 sourceRevision = 0;
  u32 tlutDataVersion = 0;
  uint64_t lastUsedFrame = 0;
};

struct CachedTextureEntry {
  gfx::TextureHandle handle;
  u32 texDataVersion = 0;
  u32 tlutObjId = 0;
  u32 tlutDataVersion = 0;
  uint64_t replacementId = 0;
  uint64_t lastUsedFrame = 0;
};

struct CachedTlutTextureEntry {
  gfx::TextureHandle handle;
  u32 tlutDataVersion = 0;
};

struct TlutObjectCache {
  CachedTlutTextureEntry tlutTexture;
  absl::flat_hash_map<DynamicPaletteKey, DynamicPaletteEntry> dynamicPaletteTextures;
  absl::flat_hash_set<u32> staticTextureUsers;
  uint64_t lastUsedFrame = 0;
};

struct TextureContentKey {
  XXH128_hash_t textureHash{};
  u32 width = 0;
  u32 height = 0;
  u32 format = 0;
  u32 mipCount = 0;
  XXH128_hash_t tlutHash{};
  u32 tlutFormat = 0;
  u16 tlutEntries = 0;

  bool operator==(const TextureContentKey& rhs) const noexcept {
    return textureHash.low64 == rhs.textureHash.low64 && textureHash.high64 == rhs.textureHash.high64 &&
           width == rhs.width && height == rhs.height && format == rhs.format && mipCount == rhs.mipCount &&
           tlutHash.low64 == rhs.tlutHash.low64 && tlutHash.high64 == rhs.tlutHash.high64 &&
           tlutFormat == rhs.tlutFormat && tlutEntries == rhs.tlutEntries;
  }

  template <typename H>
  friend H AbslHashValue(H h, const TextureContentKey& key) {
    return H::combine(std::move(h), key.textureHash.low64, key.textureHash.high64, key.width, key.height, key.format,
                      key.mipCount, key.tlutHash.low64, key.tlutHash.high64, key.tlutFormat, key.tlutEntries);
  }
};

constexpr size_t SourceKeyCacheMaxEntries = 16384;

struct SourceKeyCacheEntry {
  aurora::texture::TextureSourceKey sourceKey;
  uint32_t minTlutIndex = UINT32_MAX;
  uint32_t maxTlutIndex = 0;
};

struct SourceKeyCacheKey {
  XXH128_hash_t hash;

  bool operator==(const SourceKeyCacheKey& rhs) const noexcept {
    return hash.low64 == rhs.hash.low64 && hash.high64 == rhs.hash.high64;
  }

  template <typename H>
  friend H AbslHashValue(H h, const SourceKeyCacheKey& key) {
    return H::combine(std::move(h), key.hash.low64, key.hash.high64);
  }
};

absl::flat_hash_map<u32, CachedTextureEntry> s_textureObjectCaches;
absl::flat_hash_map<u32, TlutObjectCache> s_tlutObjectCaches;
absl::flat_hash_map<SourceKeyCacheKey, SourceKeyCacheEntry> s_sourceKeyCache;
absl::flat_hash_map<uint64_t, absl::flat_hash_set<u32>> s_replacementUsers;
TextureStats s_stats;
gfx::LruCache<TextureContentKey, gfx::TextureHandle> s_contentCache{
    {.bytes = texture::ContentCacheBudgetBytes},
    [](const gfx::TextureHandle&) { ++s_stats.evictions; },
};
// RL-NX (Stage169b): frames of a playing video. Each is a new 1.2 MiB texture that never comes back, so in the content
// cache they pushed out the level's textures and filled its whole budget. Here one lives a few frames, long enough for
// a second texture object showing the same picture.
gfx::LruCache<TextureContentKey, gfx::TextureHandle> s_streamCache{
    {.bytes = 24ull * 1024 * 1024, .idleFrames = 4, .sweepFrames = 1},
};
constexpr uint64_t StreamMinBytes = 64ull * 1024;
constexpr uint64_t StreamRecentFrames = 600; // RL-NX (Stage171): 8 missed players that rotate through many buffers
// RL-NX (Stage171): textures kept alive for non-owning TextureBind::rawRef pointers. Until this stage only a bind
// generation change emptied the list, so a playing menu video kept every frame it had shown (4949 ran out of image
// memory on the title screen). Now an entry leaves after PinFrames frames unless a texture slot still points at it.
struct PinnedTexture {
  gfx::TextureHandle handle;
  uint64_t frame = 0;
};
std::vector<PinnedTexture> s_genPinnedRefs;
uint64_t s_frameCount = 0;
constexpr uint64_t PinFrames = 4;
constexpr uint64_t MruIdleFrames = 120;
// RL-NX (Stage171): the tables of resolve_sampled_textures, out here so end_frame can empty unused entries.
struct TexMruEntry {
  u32 texObjId = 0;
  u32 texDataVersion = 0;
  u32 tlutObjId = 0;
  u32 tlutDataVersion = 0;
};
struct TexMruPayload {
  u64 lastTouchedFrame = UINT64_MAX;
  GXTexObj_ obj{};
  gfx::TextureHandle ref;
};
static constexpr size_t kTexMruSets = 256;
static std::array<std::array<TexMruEntry, 2>, kTexMruSets> s_texMruTags{};
static std::array<u8, kTexMruSets> s_texMruNext{};
static std::array<std::array<TexMruPayload, 2>, kTexMruSets> s_texMruPayloads{};
void retire_copy_texture(const GXState::CopyTextureRef& copy);
gfx::LruCache<GXState::CopyTextureKey, GXState::CopyTextureRef> s_copyCache{
    gfx::RenderTextureCacheLimits,
    retire_copy_texture,
};
uint64_t s_bindGeneration = 1;
std::atomic<uint64_t> s_pendingInvalidations = 0;
std::atomic<uint64_t> s_pendingCacheClears = 0;
// RL-NX (Stage106): Per-slot once-per-frame touch cache skips s_textureObjectCaches.find() on repeat draws.
uint64_t s_slotTouchFrame[MaxTextures]{};
u32 s_slotTouchId[MaxTextures]{};
// RL-NX (Stage147): copy textures that feed dynamic palette conversions. Their bindings must be
// re-resolved after every copy so the conversion reruns. Erased when the copy entry retires.
absl::flat_hash_set<const void*> s_paletteCopySources;

#if DEBUG
constexpr bool BuildSourceKeyForDebug = true;
#else
constexpr bool BuildSourceKeyForDebug = false;
#endif

constexpr uint32_t div_ceil(uint32_t value, uint32_t divisor) noexcept { return (value + divisor - 1) / divisor; }

void do_clear_static_texture_cache() noexcept {
  s_textureObjectCaches.clear();
  s_replacementUsers.clear();
  for (auto& [_, cache] : s_tlutObjectCaches) {
    cache.staticTextureUsers.clear();
  }
}

void apply_pending_invalidations() noexcept {
  // RL-NX (Stage117): Relaxed pre-check avoids 2 acq_rel atomic RMWs (ldaxr/stlxr) on every draw (~0.76 ms/f on Core 0).
  if (s_pendingCacheClears.load(std::memory_order_relaxed) == 0 &&
      s_pendingInvalidations.load(std::memory_order_relaxed) == 0 && s_bindGeneration != 0) [[likely]] {
    return;
  }
  const uint64_t pendingCacheClears = s_pendingCacheClears.exchange(0, std::memory_order_acq_rel);
  const uint64_t pendingInvalidations = s_pendingInvalidations.exchange(0, std::memory_order_acq_rel);
  if (pendingCacheClears != 0) {
    do_clear_static_texture_cache();
  }
  if (pendingCacheClears != 0 || pendingInvalidations != 0) {
    // RL-NX (Stage106): Invalidate per-slot touch cache when bindings or caches reset.
    std::memset(s_slotTouchId, 0, sizeof(s_slotTouchId));
  }
  s_bindGeneration += pendingCacheClears + pendingInvalidations;
  if (s_bindGeneration == 0) {
    s_bindGeneration = 1;
  }
}

DynamicPaletteKey make_dynamic_palette_key(const GXTexObj_& obj, const GXState::CopyTextureRef& source) {
  return {
      .sourceIdentity = source.handle.get(),
      .width = obj.width(),
      .height = obj.height(),
      .format = obj.format(),
  };
}

void clear_texture_dependency(u32 texObjId, u32 tlutObjId, uint64_t replacementId) {
  if (texObjId == 0) {
    return;
  }
  if (tlutObjId != 0) {
    if (auto it = s_tlutObjectCaches.find(tlutObjId); it != s_tlutObjectCaches.end()) {
      it->second.staticTextureUsers.erase(texObjId);
      if (!it->second.tlutTexture.handle && it->second.dynamicPaletteTextures.empty() &&
          it->second.staticTextureUsers.empty()) {
        s_tlutObjectCaches.erase(it);
      }
    }
  }
  if (replacementId != 0) {
    if (auto it = s_replacementUsers.find(replacementId); it != s_replacementUsers.end()) {
      it->second.erase(texObjId);
      if (it->second.empty()) {
        s_replacementUsers.erase(it);
      }
    }
  }
}

void clear_texture_dependency(u32 texObjId, const CachedTextureEntry& entry) {
  clear_texture_dependency(texObjId, entry.tlutObjId, entry.replacementId);
}

void store_cached_texture(const GXTexObj_& obj, gfx::TextureHandle handle, u32 tlutObjId = 0, u32 tlutDataVersion = 0,
                          uint64_t replacementId = 0) {
  if (obj.texObjId == 0) {
    return;
  }

  auto& entry = s_textureObjectCaches[obj.texObjId];
  if (entry.tlutObjId != tlutObjId || entry.replacementId != replacementId) {
    clear_texture_dependency(obj.texObjId, entry);
  }

  entry.handle = std::move(handle);
  entry.texDataVersion = obj.texDataVersion;
  entry.tlutObjId = tlutObjId;
  entry.tlutDataVersion = tlutDataVersion;
  entry.replacementId = replacementId;
  entry.lastUsedFrame = s_frameCount;

  if (tlutObjId != 0) {
    auto& cache = s_tlutObjectCaches[tlutObjId];
    cache.staticTextureUsers.insert(obj.texObjId);
    cache.lastUsedFrame = s_frameCount;
  }
  if (replacementId != 0) {
    s_replacementUsers[replacementId].insert(obj.texObjId);
  }
}

gfx::TextureHandle find_content_texture(const TextureContentKey& key) {
  if (const auto* handle = s_contentCache.find(key)) {
    ++s_stats.contentHits;
    return *handle;
  }
  if (const auto* handle = s_streamCache.find(key)) { // RL-NX (Stage169b)
    ++s_stats.contentHits;
    return *handle;
  }
  return {};
}

uint64_t texture_handle_size(const gfx::TextureHandle& handle) noexcept {
  if (!handle) {
    return 0;
  }
  return gfx::calc_texture_size(handle->format, handle->size.width, handle->size.height, handle->mipCount);
}

void update_cache_stats() {
  s_stats.contentCacheBytes = s_contentCache.cached_bytes();
  s_stats.contentCacheEntries = s_contentCache.cached_count();
  s_stats.copyCacheBytes = s_copyCache.cached_bytes();
  s_stats.copyCacheEntries = s_copyCache.cached_count();
  s_stats.currentCopyBytes = s_copyCache.pinned_bytes();
}

void retire_copy_texture(const GXState::CopyTextureRef& copy) {
  for (auto& [_, cache] : s_tlutObjectCaches) {
    absl::erase_if(cache.dynamicPaletteTextures,
                   [&](const auto& entry) { return entry.first.sourceIdentity == copy.handle.get(); });
  }
  s_paletteCopySources.erase(copy.handle.get()); // RL-NX (Stage147)
  ++s_stats.copyCacheEvictions;
}

void cache_content_texture(TextureContentKey key, const gfx::TextureHandle& handle) {
  const uint64_t bytes = texture_handle_size(handle);
  if (bytes == 0 || bytes > s_contentCache.budget()) {
    return;
  }
  s_contentCache.insert(std::move(key), handle, bytes);
  update_cache_stats();
}

// RL-NX (Stage169b): true when this texture object was in use a moment ago with other contents: a video or an image the
// game redraws, not one that was loaded once.
bool is_streamed_texture(const GXTexObj_& obj, const gfx::TextureHandle& handle) noexcept {
  static const bool off = [] { const char* v = std::getenv("R2_VIDEO_CACHE"); return v != nullptr && *v == '0'; }();
  if (off) { // R2_VIDEO_CACHE=0: the old behaviour, for comparison
    return false;
  }
  const auto it = s_textureObjectCaches.find(obj.texObjId);
  return obj.texObjId != 0 && it != s_textureObjectCaches.end() && it->second.handle &&
         it->second.replacementId == 0 && it->second.texDataVersion != obj.texDataVersion &&
         s_frameCount - it->second.lastUsedFrame <= StreamRecentFrames && texture_handle_size(handle) >= StreamMinBytes;
}

void cache_new_texture(const GXTexObj_& obj, TextureContentKey key, const gfx::TextureHandle& handle) {
  if (is_streamed_texture(obj, handle)) {
    s_streamCache.insert(std::move(key), handle, texture_handle_size(handle));
  } else {
    cache_content_texture(std::move(key), handle);
  }
}

// RL-NX (Stage171): once a frame (FIFO thread), let go of textures only the pins or idle MRU entries hold. Every rawRef is
// owned by its MRU payload, by its slot or by a pin, and frames in flight hold their own view references
// (register_direct_tex_set). It cannot run in resolve_sampled_textures: scenes that change no texture never get there.
void release_unused_textures() {
  const auto bound = [](const gfx::TextureRef* ref) {
    for (const auto& bind : g_gxState.textures) {
      if (bind.rawRef == ref) return true;
    }
    return false;
  };
  if (s_frameCount % 32 == 0) {
    for (size_t s = 0; s < kTexMruSets; ++s) {
      for (int w = 0; w < 2; ++w) {
        auto& payload = s_texMruPayloads[s][w];
        if (payload.ref && s_frameCount - payload.lastTouchedFrame > MruIdleFrames && !bound(payload.ref.get())) {
          payload.ref.reset();
          s_texMruTags[s][w].texObjId = 0;
        }
      }
    }
  }
  std::erase_if(s_genPinnedRefs, [&](const PinnedTexture& pin) {
    return s_frameCount - pin.frame > PinFrames && !bound(pin.handle.get());
  });
}

// RL-NX (Stage169b): who holds texture memory, every 30 s (R2_TEXMEM_LOG=<frames> for another period).
void log_texture_memory() {
  static const uint64_t period = [] {
    const char* v = std::getenv("R2_TEXMEM_LOG");
    const long long n = v != nullptr ? std::atoll(v) : 0;
    return n > 0 ? uint64_t(n) : uint64_t(1800);
  }();
  if (s_frameCount % period != 0) {
    return;
  }
  uint64_t objectBytes = 0;
  for (const auto& [id, entry] : s_textureObjectCaches) {
    if (entry.replacementId == 0) {
      objectBytes += texture_handle_size(entry.handle);
    }
  }
  uint64_t pinnedBytes = 0; // RL-NX (Stage171): may repeat textures counted elsewhere
  for (const auto& pin : s_genPinnedRefs) {
    pinnedBytes += texture_handle_size(pin.handle);
  }
  const auto hd = aurora::texture::replacement_cache_usage();
  Log.info("texture memory MiB: content {}, video {}, copies {} idle + {} current, {} objects {}, HD {}, {} pinned {}",
           s_contentCache.cached_bytes() >> 20, s_streamCache.cached_bytes() >> 20, s_copyCache.cached_bytes() >> 20,
           s_copyCache.pinned_bytes() >> 20, s_textureObjectCaches.size(), objectBytes >> 20, hd.bytes >> 20,
           s_genPinnedRefs.size(), pinnedBytes >> 20);
#ifdef AURORA_GFX_DEKO3D
  uint64_t live[3]{}; // RL-NX (Stage171): the total, so memory held by anything not listed above shows
  rlnxLiveObjects(live);
  Log.info("texture memory total: {} images {} MiB alive, {} bind groups, {} fallback binds since the last line", live[0],
           live[1] >> 20, live[2], take_fallback_group_uses());
  if (period != 1800) rlnxLogLiveImages();
#endif
}

struct TextureKeys {
  TextureContentKey contentKey;
  std::optional<aurora::texture::TextureSourceKey> sourceKey;
};

TextureKeys hash_texture_source(const GXTexObj_& obj, const GXTlutObj_* tlut, bool buildSourceKey) {
  ZoneScoped;
  const size_t textureBytes = texture::texture_source_size(obj.format(), obj.width(), obj.height(), obj.mip_count());
  CHECK(obj.has_data() && textureBytes != 0, "invalid texture source for content hash");

  TextureKeys keys;
  keys.contentKey = {
      .textureHash = XXH3_128bits(obj.data, textureBytes),
      .width = obj.width(),
      .height = obj.height(),
      .format = obj.format(),
      .mipCount = obj.mip_count(),
  };
  s_stats.hashedBytes += textureBytes;

  uint32_t minTlutIndex = UINT32_MAX;
  uint32_t maxTlutIndex = 0;
  if (buildSourceKey) {
    if (const auto it = s_sourceKeyCache.find(SourceKeyCacheKey{keys.contentKey.textureHash});
        it != s_sourceKeyCache.end()) {
      keys.sourceKey = it->second.sourceKey;
      minTlutIndex = it->second.minTlutIndex;
      maxTlutIndex = it->second.maxTlutIndex;
      buildSourceKey = false;
    }
  }
  if (buildSourceKey) {
    const size_t baseBytes = texture::texture_source_size(obj.format(), obj.width(), obj.height(), 1);
    keys.sourceKey = aurora::texture::TextureSourceKey{
        .textureHash = XXH64(obj.data, baseBytes, 0),
        .width = obj.width(),
        .height = obj.height(),
        .format = obj.format(),
        .hasTlut = is_palette_format(obj.format()),
    };

    const auto* textureData = static_cast<const uint8_t*>(obj.data);
    switch (obj.format()) {
    case GX_TF_C4:
      for (size_t i = 0; i < baseBytes; ++i) {
        minTlutIndex = std::min(
            {minTlutIndex, static_cast<uint32_t>(textureData[i] & 0xf), static_cast<uint32_t>(textureData[i] >> 4)});
        maxTlutIndex = std::max(
            {maxTlutIndex, static_cast<uint32_t>(textureData[i] & 0xf), static_cast<uint32_t>(textureData[i] >> 4)});
      }
      break;
    case GX_TF_C8:
      for (size_t i = 0; i < baseBytes; ++i) {
        minTlutIndex = std::min(minTlutIndex, static_cast<uint32_t>(textureData[i]));
        maxTlutIndex = std::max(maxTlutIndex, static_cast<uint32_t>(textureData[i]));
      }
      break;
    case GX_TF_C14X2:
      for (size_t i = 0; i + sizeof(uint16_t) <= baseBytes; i += sizeof(uint16_t)) {
        uint16_t value = 0;
        std::memcpy(&value, textureData + i, sizeof(value));
        const uint32_t index = bswap(value) & 0x3fff;
        minTlutIndex = std::min(minTlutIndex, index);
        maxTlutIndex = std::max(maxTlutIndex, index);
      }
      break;
    default:
      break;
    }

    if (s_sourceKeyCache.size() >= SourceKeyCacheMaxEntries) {
      s_sourceKeyCache.clear();
    }
    s_sourceKeyCache.emplace(SourceKeyCacheKey{keys.contentKey.textureHash},
                             SourceKeyCacheEntry{*keys.sourceKey, minTlutIndex, maxTlutIndex});
  }

  if (tlut != nullptr) {
    const size_t tlutBytes = texture::tlut_source_size(tlut->numEntries);
    CHECK(tlut->data != nullptr && tlutBytes != 0, "invalid TLUT source for content hash");
    keys.contentKey.tlutHash = XXH3_128bits(tlut->data, tlutBytes);
    keys.contentKey.tlutFormat = static_cast<u32>(tlut->format);
    keys.contentKey.tlutEntries = tlut->numEntries;
    s_stats.hashedBytes += tlutBytes;

    if (keys.sourceKey.has_value() && minTlutIndex != UINT32_MAX) {
      const size_t tlutOffset = static_cast<size_t>(minTlutIndex) * sizeof(uint16_t);
      const size_t referencedBytes = static_cast<size_t>(maxTlutIndex + 1 - minTlutIndex) * sizeof(uint16_t);
      if (tlutOffset + referencedBytes <= tlutBytes) {
        const auto* tlutData = static_cast<const uint8_t*>(tlut->data);
        keys.sourceKey->tlutHash = XXH64(tlutData + tlutOffset, referencedBytes, 0);
      }
    }
  }
  return keys;
}

gfx::TextureHandle get_tlut_texture(const GXTlutObj_& tlut) {
  if (tlut.tlutObjId != 0) {
    auto& cache = s_tlutObjectCaches[tlut.tlutObjId];
    cache.lastUsedFrame = s_frameCount;
    if (cache.tlutTexture.handle && cache.tlutTexture.tlutDataVersion == tlut.tlutDataVersion) {
      return cache.tlutTexture.handle;
    }
    cache.dynamicPaletteTextures.clear();
    for (const u32 texObjId : cache.staticTextureUsers) {
      if (const auto textureIt = s_textureObjectCaches.find(texObjId); textureIt != s_textureObjectCaches.end()) {
        const uint64_t replacementId = textureIt->second.replacementId;
        s_textureObjectCaches.erase(textureIt);
        clear_texture_dependency(texObjId, 0, replacementId);
      }
    }
    cache.staticTextureUsers.clear();
  }

  const size_t sourceBytes = texture::tlut_source_size(tlut.numEntries);
  const auto handle = gfx::new_static_texture_2d(tlut.numEntries, 1, 1, gfx::tlut_texture_format(tlut.format),
                                                 {static_cast<const u8*>(tlut.data), sourceBytes}, true, "Loaded TLUT");
  if (tlut.tlutObjId != 0) {
    auto& cache = s_tlutObjectCaches[tlut.tlutObjId];
    cache.tlutTexture.handle = handle;
    cache.tlutTexture.tlutDataVersion = tlut.tlutDataVersion;
    cache.lastUsedFrame = s_frameCount;
  }
  return handle;
}

gfx::TextureHandle resolve_dynamic_palette_texture(const GXTexObj_& obj, const GXState::CopyTextureRef& source,
                                                   const GXTlutObj_& tlut) {
  ZoneScoped;

  const auto tlutHandle = get_tlut_texture(tlut);
  auto& tlutCache = s_tlutObjectCaches[tlut.tlutObjId];
  tlutCache.lastUsedFrame = s_frameCount;
  auto& entry = tlutCache.dynamicPaletteTextures[make_dynamic_palette_key(obj, source)];
  s_paletteCopySources.insert(source.handle.get()); // RL-NX (Stage147)
  entry.lastUsedFrame = s_frameCount;
  if (!entry.handle) {
    // Use source size instead of target (logical) size.
    entry.handle = gfx::new_conv_texture(source.handle->size.width, source.handle->size.height, GX_TF_RGBA8,
                                         "GX Dynamic Palette Texture");
  }
  if (entry.sourceRevision != source.revision || entry.tlutDataVersion != tlut.tlutDataVersion) {
    gfx::queue_palette_conv({
        .variant = obj.format() == GX_TF_C4 ? gfx::tex_palette_conv::Variant::FromFloat4
                                            : gfx::tex_palette_conv::Variant::FromFloat8,
        .src = source.handle,
        .dst = entry.handle,
        .tlut = tlutHandle,
    });
    entry.sourceRevision = source.revision;
    entry.tlutDataVersion = tlut.tlutDataVersion;
  }
  return entry.handle;
}

u32 resolved_format_for_handle(const gfx::TextureHandle& handle) {
  if (!handle) {
    return GX_TF_RGBA8;
  }
  if (handle->gxFormat != gfx::InvalidTextureFormat) {
    return handle->gxFormat;
  }
  return GX_TF_RGBA8_PC;
}

void touch_bound_texture(const GXTexObj_& obj) {
  if (auto it = s_textureObjectCaches.find(obj.texObjId); it != s_textureObjectCaches.end()) {
    it->second.lastUsedFrame = s_frameCount;
    if (it->second.tlutObjId != 0) {
      if (auto tlutIt = s_tlutObjectCaches.find(it->second.tlutObjId); tlutIt != s_tlutObjectCaches.end()) {
        tlutIt->second.lastUsedFrame = s_frameCount;
      }
    }
  }

  if (!is_palette_format(obj.format()) || obj.tlut >= g_gxState.loadedTluts.size()) {
    return;
  }
  const auto copyIt = g_gxState.copyTextures.find(obj.data);
  if (copyIt == g_gxState.copyTextures.end()) {
    return;
  }
  const auto& tlut = g_gxState.loadedTluts[obj.tlut];
  if (auto tlutIt = s_tlutObjectCaches.find(tlut.tlutObjId); tlutIt != s_tlutObjectCaches.end()) {
    tlutIt->second.lastUsedFrame = s_frameCount;
    if (auto dynamicIt = tlutIt->second.dynamicPaletteTextures.find(make_dynamic_palette_key(obj, copyIt->second));
        dynamicIt != tlutIt->second.dynamicPaletteTextures.end()) {
      dynamicIt->second.lastUsedFrame = s_frameCount;
    }
  }
}

void sweep_object_caches() {
  const auto expired = [](uint64_t lastUsedFrame) {
    return s_frameCount > lastUsedFrame && s_frameCount - lastUsedFrame > texture::ObjectCacheIdleFrames;
  };

  bool evicted = false;
  for (auto it = s_textureObjectCaches.begin(); it != s_textureObjectCaches.end();) {
    if (expired(it->second.lastUsedFrame)) {
      const u32 texObjId = it->first;
      const CachedTextureEntry entry = it->second;
      s_textureObjectCaches.erase(it++);
      clear_texture_dependency(texObjId, entry);
      evicted = true;
    } else {
      ++it;
    }
  }

  for (auto cacheIt = s_tlutObjectCaches.begin(); cacheIt != s_tlutObjectCaches.end();) {
    auto& cache = cacheIt->second;
    for (auto it = cache.dynamicPaletteTextures.begin(); it != cache.dynamicPaletteTextures.end();) {
      if (expired(it->second.lastUsedFrame)) {
        cache.dynamicPaletteTextures.erase(it++);
        evicted = true;
      } else {
        ++it;
      }
    }
    if (expired(cache.lastUsedFrame) && cache.staticTextureUsers.empty() && cache.dynamicPaletteTextures.empty()) {
      s_tlutObjectCaches.erase(cacheIt++);
    } else {
      ++cacheIt;
    }
  }
  if (evicted) {
    texture::invalidate_bindings(); // RL-NX (Stage124): safe cross-frame sBindMru/sPreparedBindings retention.
  }
}

bool use_replacement(std::optional<gfx::texture_replacement::ReplacementResult> replacement, gfx::TextureHandle& handle,
                     uint64_t& replacementId) noexcept {
  if (!replacement.has_value()) {
    return false;
  }
  handle = std::move(replacement->handle);
  replacementId = replacement->id;
  if (handle) {
    ++s_stats.replacementHits;
  }
  return true;
}
} // namespace

const TextureStats& texture_stats() noexcept { return s_stats; }

namespace texture {
// RL-NX (Stage147): exact conditions under which a copy cannot change any resolved binding.
std::atomic<uint64_t> s_copyInvalidations{0}, s_copyInvalidationsSkipped{0};
bool copy_binding_unchanged(const void* previousHandle, bool previousSameKey, const void* handle) noexcept {
  return s136::on(s136::Stage138) && previousSameKey && previousHandle != nullptr && previousHandle == handle &&
         !s_paletteCopySources.contains(handle);
}
void copy_invalidation_counts(uint64_t& invalidated, uint64_t& skipped) noexcept {
  invalidated = s_copyInvalidations.load(std::memory_order_relaxed);
  skipped = s_copyInvalidationsSkipped.load(std::memory_order_relaxed);
}
GXState::CopyTextureRef resolve_copy_texture(const GXState::CopyTextureKey& key) noexcept {
  ZoneScoped;
  auto* copy = s_copyCache.pin(key);
  auto& current = g_gxState.copyTextures[key.dest];
  // RL-NX (Stage147): remember what this destination resolved to before the copy.
  const void* const previousHandle = current ? current.handle.get() : nullptr;
  const bool previousSameKey = current && current.key == key;
  if (current && current.key != key) {
    s_copyCache.unpin(current.key);
  }
  if (copy) {
    ++s_stats.copyCacheHits;
  } else {
    auto handle = gfx::tex_copy_conv::needs_conversion(key.format)
                      ? gfx::new_conv_texture(key.width, key.height, key.format, "Copy Conv Texture")
                      : gfx::new_render_texture(key.width, key.height, GX_TF_RGBA8, "Resolved Texture");
    const uint64_t bytes = texture_handle_size(handle);
    copy = &s_copyCache.insert_pinned(key, {.handle = std::move(handle), .key = key}, bytes);
    ++s_stats.copyCacheMisses;
  }
  ++copy->revision;
  current = *copy;
  current.frame = s_frameCount;
  update_cache_stats();
  // RL-NX (Stage147): a repeat copy into the same destination, key and texture handle leaves every
  // existing binding pointing at the same view, so the global generation bump (which clears all
  // texture and bind-group caches) is unnecessary. New handles, key changes and palette sources
  // still invalidate.
  if (copy_binding_unchanged(previousHandle, previousSameKey, current.handle.get())) {
    s_copyInvalidationsSkipped.fetch_add(1, std::memory_order_relaxed);
  } else {
    s_copyInvalidations.fetch_add(1, std::memory_order_relaxed);
    invalidate_bindings();
  }
  return current;
}

uint64_t frame_count() noexcept { return s_frameCount; }

size_t texture_source_size(u32 format, u32 width, u32 height, u32 mipCount) noexcept {
  if (width == 0 || height == 0 || mipCount == 0) {
    return 0;
  }

  uint64_t total = 0;
  for (u32 mip = 0; mip < mipCount; ++mip) {
    const uint64_t mipWidth = std::max(width >> mip, 1u);
    const uint64_t mipHeight = std::max(height >> mip, 1u);
    switch (format) {
    case GX_TF_R8_PC:
      total += mipWidth * mipHeight;
      break;
    case GX_TF_RG8_PC:
      total += mipWidth * mipHeight * 2;
      break;
    case GX_TF_RGBA8_PC:
      total += mipWidth * mipHeight * 4;
      break;
    case GX_TF_BC1_PC:
      total += div_ceil(static_cast<u32>(mipWidth), 4) * div_ceil(static_cast<u32>(mipHeight), 4) * 8;
      break;
    case GX_TF_I4:
    case GX_TF_C4:
    case GX_TF_CMPR:
      total += div_ceil(static_cast<u32>(mipWidth), 8) * div_ceil(static_cast<u32>(mipHeight), 8) * 32;
      break;
    case GX_TF_I8:
    case GX_TF_IA4:
    case GX_TF_C8:
      total += div_ceil(static_cast<u32>(mipWidth), 8) * div_ceil(static_cast<u32>(mipHeight), 4) * 32;
      break;
    case GX_TF_IA8:
    case GX_TF_RGB565:
    case GX_TF_RGB5A3:
    case GX_TF_C14X2:
      total += div_ceil(static_cast<u32>(mipWidth), 4) * div_ceil(static_cast<u32>(mipHeight), 4) * 32;
      break;
    case GX_TF_RGBA8:
      total += div_ceil(static_cast<u32>(mipWidth), 4) * div_ceil(static_cast<u32>(mipHeight), 4) * 64;
      break;
    default:
      return 0;
    }
  }
  CHECK(total <= SIZE_MAX, "texture source size overflow");
  return static_cast<size_t>(total);
}

size_t tlut_source_size(u16 numEntries) noexcept { return static_cast<size_t>(numEntries) * sizeof(u16); }

void invalidate_bindings() noexcept { s_pendingInvalidations.fetch_add(1, std::memory_order_release); }

uint64_t current_bind_generation() noexcept {
  apply_pending_invalidations();
  return s_bindGeneration;
}

void invalidate_replacement(uint64_t replacementId) noexcept {
  const auto users = s_replacementUsers.find(replacementId);
  if (users == s_replacementUsers.end()) {
    return;
  }

  auto texObjIds = std::move(users->second);
  s_replacementUsers.erase(users);
  for (const u32 texObjId : texObjIds) {
    const auto it = s_textureObjectCaches.find(texObjId);
    if (it == s_textureObjectCaches.end()) {
      continue;
    }
    const CachedTextureEntry entry = it->second;
    s_textureObjectCaches.erase(it);
    clear_texture_dependency(texObjId, entry.tlutObjId, 0);
  }
}

gfx::TextureHandle resolve_static_texture(const GXTexObj_& obj) {
  ZoneScoped;

  if (obj.texObjId != 0) {
    if (const auto it = s_textureObjectCaches.find(obj.texObjId); it != s_textureObjectCaches.end()) {
      auto& entry = it->second;
      if (entry.handle && entry.texDataVersion == obj.texDataVersion && entry.tlutObjId == 0) {
        entry.lastUsedFrame = s_frameCount;
        ++s_stats.objectHits;
        return entry.handle;
      }
    }
  }

  gfx::TextureHandle handle;
  uint64_t replacementId = 0;
  std::optional<TextureKeys> keys;
  if (!use_replacement(gfx::texture_replacement::find_pointer_replacement(obj), handle, replacementId)) {
    const bool buildSourceKey = gfx::texture_replacement::should_build_source_key() || BuildSourceKeyForDebug;
    keys = hash_texture_source(obj, nullptr, buildSourceKey);
    if (keys->sourceKey.has_value()) {
      use_replacement(gfx::texture_replacement::find_source_replacement(obj, *keys->sourceKey), handle, replacementId);
    }
  }
  if (!handle) {
    if (!keys.has_value()) {
      keys = hash_texture_source(obj, nullptr, BuildSourceKeyForDebug);
    }
    handle = find_content_texture(keys->contentKey);
    if (!handle) {
#if DEBUG
      const auto name = gfx::texture_replacement::build_texture_replacement_name(*keys->sourceKey);
      const auto nameStr = name.c_str();
#else
      const auto nameStr = "GX Static Texture";
#endif
      const size_t sourceBytes = texture_source_size(obj.format(), obj.width(), obj.height(), obj.mip_count());
      handle = gfx::new_static_texture_2d(obj.width(), obj.height(), obj.mip_count(), obj.format(),
                                          {static_cast<const uint8_t*>(obj.data), sourceBytes}, false, nameStr);
      ++s_stats.misses;
      s_stats.uploadBytes += texture_handle_size(handle);
      cache_new_texture(obj, std::move(keys->contentKey), handle); // RL-NX (Stage169b)
    }
  }
  if (!obj.no_cache()) {
    store_cached_texture(obj, handle, 0, 0, replacementId);
  }
#if defined(RL_NX_PCTEST) // RL-NX (Stage175): R2_HD_LOG=1: every texture resolved anew, and what it got
  static const bool hdLog = std::getenv("R2_HD_LOG") != nullptr;
  if (hdLog) Log.warn("bind: frame {} object {} version {} {}x{} format {} mips {} replacement {} got {}x{} mips {}", gfx::current_frame(), obj.texObjId,
                      obj.texDataVersion, obj.width(), obj.height(), u32(obj.format()), obj.mip_count(), replacementId,
                      handle ? handle->size.width : 0, handle ? handle->size.height : 0, handle ? handle->mipCount : 0);
#endif
  return handle;
}

gfx::TextureHandle resolve_static_palette_texture(const GXTexObj_& obj, const GXTlutObj_& tlut) {
  ZoneScoped;

  if (obj.texObjId != 0) {
    if (const auto it = s_textureObjectCaches.find(obj.texObjId); it != s_textureObjectCaches.end()) {
      auto& entry = it->second;
      if (entry.handle && entry.texDataVersion == obj.texDataVersion && entry.tlutObjId == tlut.tlutObjId &&
          entry.tlutDataVersion == tlut.tlutDataVersion) {
        entry.lastUsedFrame = s_frameCount;
        if (auto tlutIt = s_tlutObjectCaches.find(tlut.tlutObjId); tlutIt != s_tlutObjectCaches.end()) {
          tlutIt->second.lastUsedFrame = s_frameCount;
        }
        ++s_stats.objectHits;
        return entry.handle;
      }
    }
  }

  gfx::TextureHandle handle;
  uint64_t replacementId = 0;
  std::optional<TextureKeys> keys;
  if (!use_replacement(gfx::texture_replacement::find_pointer_replacement(obj), handle, replacementId)) {
    keys = hash_texture_source(obj, &tlut, gfx::texture_replacement::should_build_source_key());
    if (keys->sourceKey.has_value()) {
      use_replacement(gfx::texture_replacement::find_source_replacement(obj, *keys->sourceKey), handle, replacementId);
    }
  }
  if (!handle) {
    if (!keys.has_value()) {
      keys = hash_texture_source(obj, &tlut, false);
    }
    handle = find_content_texture(keys->contentKey);
    if (!handle) {
      const size_t textureBytes = texture_source_size(obj.format(), obj.width(), obj.height(), obj.mip_count());
      const size_t tlutBytes = tlut_source_size(tlut.numEntries);
      auto converted = gfx::convert_texture_palette(obj.format(), obj.width(), obj.height(), obj.mip_count(),
                                                    {static_cast<const u8*>(obj.data), textureBytes}, tlut.format,
                                                    tlut.numEntries, {static_cast<const u8*>(tlut.data), tlutBytes});
      if (converted.data.empty()) {
        return {};
      }
      handle = gfx::new_static_texture_2d(obj.width(), obj.height(), obj.mip_count(), GX_TF_RGBA8_PC,
                                          {converted.data.data(), converted.data.size()}, false,
                                          "GX Static Palette Texture");
      handle->hasArbitraryMips = converted.hasArbitraryMips;
      ++s_stats.misses;
      s_stats.uploadBytes += texture_handle_size(handle);
      cache_new_texture(obj, std::move(keys->contentKey), handle); // RL-NX (Stage169b)
    }
  }
  if (!obj.no_cache() && !tlut.no_cache()) {
    store_cached_texture(obj, handle, tlut.tlutObjId, tlut.tlutDataVersion, replacementId);
  }
  return handle;
}

void end_frame() noexcept {
  // RL-NX: R2_COPY_CACHE_MB / R2_CONTENT_CACHE_MB (PERF_HANDOFF 9.8). The defaults - copy cache 64 MiB with
  // 32 idle frames and a sweep every 16 - are the first thing to rule out for streamed art that is uploaded
  // every frame: an evicted copy texture is a draw that samples nothing. R2_STRICT raises both.
  static bool budgetsApplied = false;
  if (!budgetsApplied) {
    budgetsApplied = true;
    if (const char* v = std::getenv("R2_COPY_CACHE_MB")) s_copyCache.set_budget(uint64_t(std::atoll(v)) << 20);
    if (const char* v = std::getenv("R2_CONTENT_CACHE_MB")) s_contentCache.set_budget(uint64_t(std::atoll(v)) << 20);
  }
  const auto streamingStats = gfx::texture_replacement::process_streaming();
  s_stats.pendingLoads = streamingStats.pendingLoads;
  s_stats.publishes = streamingStats.publishes;
  s_stats.publishBytes = streamingStats.publishBytes;
  TracyPlot("aurora: textureUploadBytes", static_cast<int64_t>(s_stats.uploadBytes));
  TracyPlot("aurora: textureHashedBytes", static_cast<int64_t>(s_stats.hashedBytes));
  TracyPlot("aurora: textureObjectHits", static_cast<int64_t>(s_stats.objectHits));
  TracyPlot("aurora: textureContentHits", static_cast<int64_t>(s_stats.contentHits));
  TracyPlot("aurora: textureCacheBytes", static_cast<int64_t>(s_contentCache.cached_bytes()));
  TracyPlot("aurora: textureCacheEntries", static_cast<int64_t>(s_contentCache.cached_count()));
  TracyPlot("aurora: copyTextureCacheBytes", static_cast<int64_t>(s_stats.copyCacheBytes));
  TracyPlot("aurora: copyTextureCacheEntries", static_cast<int64_t>(s_stats.copyCacheEntries));
  TracyPlot("aurora: copyTextureCacheHits", static_cast<int64_t>(s_stats.copyCacheHits));
  TracyPlot("aurora: copyTextureCacheMisses", static_cast<int64_t>(s_stats.copyCacheMisses));
  TracyPlot("aurora: copyTextureCacheEvictions", static_cast<int64_t>(s_stats.copyCacheEvictions));
  TracyPlot("aurora: currentCopyTextureBytes", static_cast<int64_t>(s_copyCache.pinned_bytes()));
  TracyPlot("aurora: texturePendingReplacementLoads", static_cast<int64_t>(s_stats.pendingLoads));
  TracyPlot("aurora: textureReplacementPublishes", static_cast<int64_t>(s_stats.publishes));
  TracyPlot("aurora: textureReplacementPublishBytes", static_cast<int64_t>(s_stats.publishBytes));

  s_stats = {};
  s_stats.pendingLoads = streamingStats.pendingLoads;
  s_stats.publishes = streamingStats.publishes;
  s_stats.publishBytes = streamingStats.publishBytes;
  ++s_frameCount;
  apply_pending_invalidations();
  sweep_object_caches();
  release_unused_textures(); // RL-NX (Stage171)
  s_copyCache.end_frame();
  s_contentCache.end_frame();
  s_streamCache.end_frame(); // RL-NX (Stage169b)
#ifdef AURORA_GFX_DEKO3D
  if (rlnxTakeLowImageMemory() != 0) { // RL-NX (Stage171): no room for a whole image chunk; textures in use stay
    Log.warn("image memory is short: dropping {} MiB of cached textures", s_contentCache.cached_bytes() >> 20);
    s_contentCache.clear();
    s_streamCache.clear();
  }
#endif
  log_texture_memory();
  update_cache_stats();
}

void shutdown() noexcept {
  clear_copy_texture_cache();
  s_copyCache.set_budget(gfx::RenderTextureCacheLimits.bytes);
  s_textureObjectCaches.clear();
  s_tlutObjectCaches.clear();
  s_replacementUsers.clear();
  s_contentCache.clear();
  s_streamCache.clear(); // RL-NX (Stage169b)
  s_genPinnedRefs.clear(); // RL-NX (Stage171)
  s_sourceKeyCache.clear();
  s_contentCache.set_budget(ContentCacheBudgetBytes);
  s_frameCount = 0;
  s_bindGeneration = 1;
  s_pendingInvalidations.store(0, std::memory_order_release);
  s_pendingCacheClears.store(0, std::memory_order_release);
  s_stats = {};
}

void set_content_cache_budget_for_testing(uint64_t bytes) noexcept {
  s_contentCache.set_budget(bytes);
  update_cache_stats();
}

void set_copy_cache_budget_for_testing(uint64_t bytes) noexcept {
  s_copyCache.set_budget(bytes);
  update_cache_stats();
}
} // namespace texture

void evict_texture_object(u32 texObjId) noexcept {
  if (const auto it = s_textureObjectCaches.find(texObjId); it != s_textureObjectCaches.end()) {
    const CachedTextureEntry entry = it->second;
    s_textureObjectCaches.erase(it);
    clear_texture_dependency(texObjId, entry);
    texture::invalidate_bindings(); // RL-NX (Stage124): safe cross-frame sBindMru/sPreparedBindings retention.
  }
  // If there is a loaded slot with this ID, mark it as no_cache to avoid inserting it when it's resolved.
  // This also handles the case where the texture was created, loaded, and immediately destroyed before we resolved it.
  for (auto& obj : g_gxState.loadedTextures) {
    if (obj.texObjId == texObjId) {
      obj.set_no_cache(true);
    }
  }
}

void evict_tlut_object(u32 tlutObjId) noexcept {
  if (const auto it = s_tlutObjectCaches.find(tlutObjId); it != s_tlutObjectCaches.end()) {
    for (const u32 texObjId : it->second.staticTextureUsers) {
      if (const auto textureIt = s_textureObjectCaches.find(texObjId); textureIt != s_textureObjectCaches.end()) {
        const uint64_t replacementId = textureIt->second.replacementId;
        s_textureObjectCaches.erase(textureIt);
        clear_texture_dependency(texObjId, 0, replacementId);
      }
    }
    s_tlutObjectCaches.erase(it);
  }
  for (auto& obj : g_gxState.loadedTluts) {
    if (obj.tlutObjId == tlutObjId) {
      obj.set_no_cache(true);
    }
  }
  texture::invalidate_bindings();
}

void clear_copy_texture_cache() noexcept {
  g_gxState.copyTextures.clear();
  s_copyCache.clear();
  update_cache_stats();
  texture::invalidate_bindings();
}

void clear_static_texture_cache() noexcept { s_pendingCacheClears.fetch_add(1, std::memory_order_release); }

void evict_copy_texture(const void* dest) noexcept {
  g_gxState.copyTextures.erase(dest);
  s_copyCache.erase_if([&](const auto& key) { return key.dest == dest; });
  update_cache_stats();
  texture::invalidate_bindings();
}

void resolve_sampled_textures(const ShaderInfo& info, u8 dirtyMask) noexcept { // RL-NX (Stage155): dirtyMask fast path
  ZoneScoped;
  apply_pending_invalidations();

  // RL-NX (Stage131/132/134): 512-entry direct-mapped O(1) hash cache covering BOTH regular and palette textures
  // across all slots (replaces 8-entry linear scan that thrashed on Hoth's 50-150 textures/frame),
  // with per-entry lastTouchedFrame so touch_bound_texture() runs at most once per frame per unique texture.
  // RL-NX (Stage164): Drop redundant u64 generation (s_slotMruGen != s_bindGeneration clears all texObjId=0).
  // Shrinks TexMruEntry 24 B -> 16 B and s_texMruTags 12 KB -> 8 KB (exact 4 entries per 64 B cache line).
  // RL-NX (Stage144/162): Split hot tags (12 KB, L1D-resident on Cortex-A57) from cold payloads (~42 KB)
  // so 2-way MRU probes never pull cold GXTexObj_/TextureHandle lines into L1D on misses.
  static u64 s_slotMruGen = 0;
  if (s_slotMruGen != s_bindGeneration) {
    s_slotMruGen = s_bindGeneration;
    dirtyMask = 0xFFu; // RL-NX (Stage155): generation bump forces full refresh of sampled slots.
    s_genPinnedRefs.clear();
    if (s_genPinnedRefs.capacity() < 1024) s_genPinnedRefs.reserve(1024);
    for (size_t s = 0; s < kTexMruSets; ++s) {
      for (int w = 0; w < 2; ++w) {
        s_texMruTags[s][w].texObjId = 0;
        s_texMruPayloads[s][w].ref.reset();
      }
      s_texMruNext[s] = 0;
    }
  }
  // RL-NX (Stage117/133/134/155): Iterate only set & dirty bits of sampledTextures; O(1) direct-mapped lookup covers regular + palette textures,
  // and MRU hits use non-owning rawRef (zero std::shared_ptr _M_add_ref / _M_release atomic traffic).
  unsigned mask = static_cast<unsigned>(info.sampledTextures.to_ulong()) & static_cast<unsigned>(dirtyMask);
  while (mask != 0) {
    const u32 i = static_cast<u32>(__builtin_ctz(mask));
    mask &= mask - 1u;

    const GXTexObj_& loadedObj = g_gxState.loadedTextures[i];
    auto& textureBind = g_gxState.textures[i];
    const bool isPal = is_palette_format(loadedObj.format());
    u32 palTlutId = 0, palTlutVer = 0;
    bool canMru = (loadedObj.texObjId != 0);
    if (isPal) {
      const auto tlutIdx = static_cast<size_t>(loadedObj.tlut);
      if (tlutIdx < g_gxState.loadedTluts.size() && g_gxState.loadedTluts[tlutIdx].data != nullptr) {
        palTlutId = g_gxState.loadedTluts[tlutIdx].tlutObjId;
        palTlutVer = g_gxState.loadedTluts[tlutIdx].tlutDataVersion;
      } else {
        canMru = false;
      }
    }
    if (canMru && textureBind.generation == s_bindGeneration &&
        loadedObj.texObjId == textureBind.texObj.texObjId &&
        loadedObj.texDataVersion == textureBind.texObj.texDataVersion &&
        (!isPal || (textureBind.tlutObjId == palTlutId && textureBind.tlutDataVersion == palTlutVer))) [[likely]] {
      // RL-NX (Stage106): Touch LRU timestamp at most once per frame per bound texture slot.
      if (s_slotTouchId[i] != loadedObj.texObjId || s_slotTouchFrame[i] != s_frameCount) {
        s_slotTouchId[i] = loadedObj.texObjId;
        s_slotTouchFrame[i] = s_frameCount;
        touch_bound_texture(loadedObj);
      }
      continue;
    }

    const size_t setIdx = static_cast<size_t>(((loadedObj.texObjId * 2654435761u) ^ (palTlutId * 2246822519u)) & (kTexMruSets - 1));
    if (canMru) {
      auto& tags = s_texMruTags[setIdx];
      const u8 nextW = s_texMruNext[setIdx];
      bool mruHit = false;
      for (unsigned probe = 0; probe < 2; ++probe) {
        const unsigned w = nextW ^ 1u ^ probe;
        const auto& e = tags[w];
        if (e.texObjId == loadedObj.texObjId && e.texDataVersion == loadedObj.texDataVersion &&
            e.tlutObjId == palTlutId && e.tlutDataVersion == palTlutVer) [[likely]] {
          auto& payload = s_texMruPayloads[setIdx][w];
          textureBind.texObj = payload.obj;
          textureBind.rawRef = payload.ref.get();
          __builtin_prefetch(textureBind.rawRef, 0, 3); // RL-NX (Stage167): build_bind_groups reads it next
          textureBind.tlutObjId = palTlutId;
          textureBind.tlutDataVersion = palTlutVer;
          textureBind.generation = s_bindGeneration;
          if (payload.lastTouchedFrame != s_frameCount) {
            payload.lastTouchedFrame = s_frameCount;
            touch_bound_texture(loadedObj);
          }
          s_texMruNext[setIdx] = static_cast<u8>(w ^ 1);
          mruHit = true;
          break;
        }
      }
      if (mruHit) continue;
    }

    GXTexObj_ obj = loadedObj;
    gfx::TextureHandle handle;
    // RL-NX (Stage124): Skip copyTextures hash lookup when no copy textures exist.
    const GXState::CopyTextureRef* copyRef = nullptr;
    if (!g_gxState.copyTextures.empty()) {
      const auto copyIt = g_gxState.copyTextures.find(obj.data);
      if (copyIt != g_gxState.copyTextures.end()) {
        copyRef = &copyIt->second;
      }
    }
    if (isPal) {
      const auto tlutIdx = static_cast<size_t>(obj.tlut);
      if (tlutIdx < g_gxState.loadedTluts.size()) {
        const auto& tlut = g_gxState.loadedTluts[tlutIdx];
        if (tlut.data != nullptr) {
          if (copyRef != nullptr) {
            handle = resolve_dynamic_palette_texture(obj, *copyRef, tlut);
          } else if (obj.has_data()) {
            handle = texture::resolve_static_palette_texture(obj, tlut);
          }
        }
      }
    } else if (copyRef != nullptr) {
      handle = copyRef->handle;
    } else if (obj.has_data()) {
      handle = texture::resolve_static_texture(obj);
    }

    obj.mFormat = resolved_format_for_handle(handle);
    if (canMru && handle) {
      s_genPinnedRefs.push_back({handle, s_frameCount});
      auto& tags = s_texMruTags[setIdx];
      const u8 victim = (tags[0].texObjId == 0) ? 0u : ((tags[1].texObjId == 0) ? 1u : s_texMruNext[setIdx]);
      tags[victim] = TexMruEntry{obj.texObjId, obj.texDataVersion, palTlutId, palTlutVer};
      // RL-NX (Stage171): the replaced texture may still be bound through a rawRef
      if (auto& old = s_texMruPayloads[setIdx][victim].ref) s_genPinnedRefs.push_back({std::move(old), s_frameCount});
      s_texMruPayloads[setIdx][victim] = TexMruPayload{s_frameCount, obj, handle};
      s_texMruNext[setIdx] = static_cast<u8>(victim ^ 1);
    }
    textureBind = gfx::TextureBind{obj, std::move(handle), s_bindGeneration, palTlutId, palTlutVer};
  }
}
} // namespace aurora::gx
