// The shadows of Aurora's WebGPU textures, views, samplers and bind groups (dk_objects.hpp).
// The __wrap_ functions below take the place of Dawn's for every caller in the NRO
// (switch/deko/wrap-symbols.txt, linked by switch/cmake/GraphicsLink.cmake):
// each calls Dawn's (__real_) and keeps the shadow in step.
#include "dk_objects.hpp"

#include <cstdio>
#include <map>
#include <unordered_map>
#include <vector>
#include <string>
#include <algorithm>
#include <cstring>
#include <mutex>

#include <absl/container/flat_hash_map.h>

extern "C" int sfaSwitchMenuIniValue(const char* key, int def) __attribute__((weak));

std::recursive_mutex &kartpad_deko_object_mutex();

extern "C" {
void kartpad_deko_group_create(WGPUBindGroup, const WGPUBindGroupDescriptor*);
void kartpad_deko_group_ref(WGPUBindGroup, int);
void kartpad_deko_group_destroy(WGPUBindGroup); // RL-NX (Stage101)
WGPUTexture __real_wgpuDeviceCreateTexture(WGPUDevice device, WGPUTextureDescriptor const* descriptor);
void __real_wgpuTextureAddRef(WGPUTexture texture);
void __real_wgpuTextureRelease(WGPUTexture texture);
WGPUTextureView __real_wgpuTextureCreateView(WGPUTexture texture, WGPUTextureViewDescriptor const* descriptor);
void __real_wgpuTextureViewAddRef(WGPUTextureView view);
void __real_wgpuTextureViewRelease(WGPUTextureView view);
WGPUSampler __real_wgpuDeviceCreateSampler(WGPUDevice device, WGPUSamplerDescriptor const* descriptor);
void __real_wgpuSamplerAddRef(WGPUSampler sampler);
void __real_wgpuSamplerRelease(WGPUSampler sampler);
WGPUBindGroup __real_wgpuDeviceCreateBindGroup(WGPUDevice device, WGPUBindGroupDescriptor const* descriptor);
void __real_wgpuBindGroupAddRef(WGPUBindGroup group);
void __real_wgpuBindGroupRelease(WGPUBindGroup group);
}

namespace aurora::gfx::dk {
using swdk::R;
using swdk::dklog;

namespace {

// Every lookup and update is a short map operation, so a plain mutex: on devkitPro newlib a
// shared_mutex is a pthread rwlock whose every unlock broadcasts a condition variable (a kernel
// call), and draws looked objects up several times each.
// SFA-NX: open-addressing maps (absl, as Aurora uses) instead of std::unordered_map. Each unordered_map insert
// allocated a node (one per bind group, created per draw batch, and per view) and each lookup did a modulo
// and a pointer chase while holding g_mutex, which the FIFO thread and the render worker share. A flat map
// stores the entry in its slot array: no allocation per object, shorter time under the lock. Values are
// shadow pointers, so a rehash moves only the pointers; no iterator is kept past its lock.
template <class T> using ShadowMap = absl::flat_hash_map<const void*, T*>;
std::mutex g_mutex;
ShadowMap<Tex> g_textures;
ShadowMap<View> g_views;
ShadowMap<Samp> g_samplers;
ShadowMap<BindGroup> g_bindGroups;
ObjectStats g_stats;  // under g_mutex
// RL-NX (Stage101/127): Split erase vs insert epochs so object creation only invalidates negative TLS entries,
// never wiping live positive hits across Core 0 / Core 2.
struct EpochPair {
    std::atomic<uint64_t> erase{1};
    std::atomic<uint64_t> insert{1};
};
EpochPair g_texEpoch;
EpochPair g_viewEpoch;
EpochPair g_sampEpoch;
EpochPair g_bgEpoch;

// descriptor slots of released views, retired by the render worker
std::mutex g_slotMutex;
std::vector<uint32_t> g_freedSlots;

// The - menu's Render compression, read once at the first texture: hardware compression for colour
// render targets (1) or colour and depth (2). Saves memory bandwidth when the GPU reads and writes them.
bool g_compression = false;
bool g_depthCompression = false;

// The shadow for a Dawn handle, or null.
template <class T> T* find(ShadowMap<T>& map, const void* h) {
    if (!h) return nullptr;
    std::lock_guard<std::mutex> lock(g_mutex);
    auto it = map.find(h);
    return it == map.end() ? nullptr : it->second;
}
// RL-NX (Stage101/127/166): 512x2-way (1024-entry) heap-allocated TLS lookup for live refs eliminates the
// 27.7k-sample g_mutex contention storm with zero .tbss array growth (nextWay lives in the heap Cache struct).
template <class T> T* find_live(ShadowMap<T>& map, const EpochPair& ep, const void* h) {
    if (!h) return nullptr;
    struct Slot { const void* h = nullptr; T* ptr = nullptr; };
    struct Set { Slot way[2]; };
    constexpr size_t kSets = 512u;
    struct Cache { Set sets[kSets]{}; uint8_t nextWay[kSets]{}; };
    thread_local std::unique_ptr<Cache> cache;
    thread_local uint64_t cachedEraseEp = 0;
    const uint64_t eraseEp = ep.erase.load(std::memory_order_acquire);
    if (!cache) [[unlikely]] {
        cache = std::make_unique<Cache>();
        cachedEraseEp = eraseEp;
    } else if (cachedEraseEp != eraseEp) [[unlikely]] {
        std::memset(cache->sets, 0, sizeof(cache->sets));
        cachedEraseEp = eraseEp;
    }
    const uintptr_t bits = reinterpret_cast<uintptr_t>(h);
    const size_t idx = ((bits >> 5) ^ (bits >> 14)) & (kSets - 1u);
    Set& set = cache->sets[idx];
    if (set.way[0].h == h) [[likely]] {
        cache->nextWay[idx] = 1u;
        return set.way[0].ptr;
    }
    if (set.way[1].h == h) [[likely]] {
        cache->nextWay[idx] = 0u;
        return set.way[1].ptr;
    }
    T* ptr = nullptr;
    uint64_t epAfter = 0;
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        auto it = map.find(h);
        if (it != map.end()) ptr = it->second;
        epAfter = ep.erase.load(std::memory_order_relaxed);
    }
    if (ptr != nullptr && epAfter == cachedEraseEp) {
        const uint8_t victim = (set.way[0].h == nullptr) ? 0u : ((set.way[1].h == nullptr) ? 1u : cache->nextWay[idx]);
        set.way[victim] = {h, ptr};
        cache->nextWay[idx] = static_cast<uint8_t>(victim ^ 1u);
    }
    return ptr;
}

// WebGPU to deko3d conversions: label text, view swizzle, sampler wrap mode.
const char* label_of(WGPUStringView s) {
    return s.data ? s.data : "";
}

DkImageSwizzle swizzle_of(WGPUComponentSwizzle s, DkImageSwizzle identity) {
    switch (s) {
    case WGPUComponentSwizzle_Zero: return DkImageSwizzle_Zero;
    case WGPUComponentSwizzle_One: return DkImageSwizzle_One;
    case WGPUComponentSwizzle_R: return DkImageSwizzle_Red;
    case WGPUComponentSwizzle_G: return DkImageSwizzle_Green;
    case WGPUComponentSwizzle_B: return DkImageSwizzle_Blue;
    case WGPUComponentSwizzle_A: return DkImageSwizzle_Alpha;
    default: return identity;
    }
}

DkWrapMode wrap_of(WGPUAddressMode m) {
    switch (m) {
    case WGPUAddressMode_Repeat: return DkWrapMode_Repeat;
    case WGPUAddressMode_MirrorRepeat: return DkWrapMode_MirroredRepeat;
    default: return DkWrapMode_ClampToEdge;  // ClampToEdge, Undefined (WebGPU's default)
    }
}

// FNV-1a over raw bytes (the sampler cache key).
uint64_t fnv_bytes(const void* p, size_t n, uint64_t h = 0xCBF29CE484222325ull) {
    const uint8_t* b = static_cast<const uint8_t*>(p);
    for (size_t i = 0; i < n; i++) h = (h ^ b[i]) * 0x100000001B3ull;
    return h;
}

// ---- destruction (the last reference): under no lock; the maps were updated by the caller
void destroy(Tex* t) {
    if (t->valid) swdk::image_free_deferred(t->mem);
    delete t;
}
void release_tex(Tex* t);
void destroy(View* v) {
    if (v->slot) {
        std::lock_guard<std::mutex> lock(g_slotMutex);
        g_freedSlots.push_back(v->slot);
    }
    Tex* t = v->tex;
    delete v;
    if (t) release_tex(t);
}
void release_view(View* v);
void release_sampler(Samp* s);
void destroy(Samp* s) { delete s; }
void destroy(BindGroup* g) {
    for (auto& e : g->entries) {
        if (e.view) release_view(e.view);
        if (e.sampler) release_sampler(e.sampler);
    }
    delete g;
}

// Drops one reference; at zero the shadow leaves its map and the caller destroys it (true).
template <class T> bool drop(ShadowMap<T>& map, EpochPair& ep, T* obj, uint64_t ObjectStats::*alive) {
    if (obj->refs.fetch_sub(1, std::memory_order_acq_rel) != 1) return false;
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        auto it = map.find(obj->handle);
        if (it != map.end() && it->second == obj) map.erase(it);
        ep.erase.fetch_add(1, std::memory_order_release);  // RL-NX (Stage101/127)
        ep.insert.fetch_add(1, std::memory_order_release);
        g_stats.*alive -= 1;
    }
    return true;
}

// Release helpers: drop a reference and destroy the shadow (and what it references) at zero.
void release_tex(Tex* t) {
    if (drop(g_textures, g_texEpoch, t, &ObjectStats::textures)) {
        {
            std::lock_guard<std::mutex> lock(g_mutex);
            if (t->valid) g_stats.imageBytes -= t->mem.size;
        }
        destroy(t);
    }
}
void release_view(View* v) {
    if (drop(g_views, g_viewEpoch, v, &ObjectStats::views)) destroy(v);
}
void release_sampler(Samp* s) {
    if (drop(g_samplers, g_sampEpoch, s, &ObjectStats::samplers)) destroy(s);
}
// SFA-NX: drop a reference without the API lock when it is not the last one (the shadow stays alive, and
// Dawn's own count is at least the shadow's, so Dawn frees nothing either). The last reference takes the
// locked path. aurora copies a sampler per draw (AddRef + Release on the FIFO thread).
template <class T> bool release_not_last(T* obj) {
    auto n = obj->refs.load(std::memory_order_relaxed);
    while (n > 1) {
        if (obj->refs.compare_exchange_weak(n, n - 1, std::memory_order_acq_rel, std::memory_order_relaxed)) {
            return true;
        }
    }
    return false;
}
bool release_bind_group(BindGroup* g) {
    if (drop(g_bindGroups, g_bgEpoch, g, &ObjectStats::bindGroups)) {
        destroy(g);
        return true;
    }
    return false;
}

// ---- creation
// Builds the native image for a new texture: format, dimensions and mip levels from the WebGPU descriptor,
// render/2D-engine usage flags, optional compression, memory from the image heap. A format deko3d lacks
// leaves the shadow invalid (logged; its draws sample the empty texture).
Tex* make_texture(WGPUTexture handle, const WGPUTextureDescriptor& d) {
    static bool once = [] {
        const int menu = sfaSwitchMenuIniValue ? sfaSwitchMenuIniValue("compression", 0) : 0;
        g_compression = swdk::env_flag("COS_DK_COMPRESSION", menu >= 1);
        g_depthCompression = g_compression && menu >= 2;
        dklog("textures: images in the deko3d image heap; render targets: colour %s, depth %s (menu Render compression)",
              g_compression ? "compressed" : "uncompressed", g_depthCompression ? "compressed" : "uncompressed");
        return true;
    }();
    (void)once;
    auto* t = new Tex;
    t->handle = handle;
    t->wformat = d.format;
    t->width = std::max<uint32_t>(d.size.width, 1);
    t->height = std::max<uint32_t>(d.size.height, 1);
    t->layers = std::max<uint32_t>(d.size.depthOrArrayLayers, 1);
    t->mips = std::max<uint32_t>(d.mipLevelCount, 1);
    t->samples = std::max<uint32_t>(d.sampleCount, 1);
    t->usage = d.usage;
    t->label = label_of(d.label);
    // RL-NX: textures are created on the FIFO thread, so the id comes from an atomic counter.
    static std::atomic<uint32_t> nextId{1};
    t->id = nextId.fetch_add(1, std::memory_order_relaxed);
    const FormatInfo f = format_info(d.format);
    t->format = f.format;
    t->depth = f.depth;
    t->compressed = f.compressed;
    t->blockW = f.blockW;
    t->blockH = f.blockH;
    t->blockBytes = f.blockBytes;
    if (f.format == DkImageFormat_None) {
        std::lock_guard<std::mutex> lock(g_mutex);
        if (g_stats.unknownFormats++ < 16)
            dklog("textures: WebGPU format 0x%X (%s, %ux%u) has no deko3d format: not drawn", unsigned(d.format),
                  t->label.c_str(), t->width, t->height);
        return t;
    }
    if (t->samples > 1) {
        static int logged = 0;
        if (logged++ < 4)
            dklog("textures: %s asks for %u samples; drawn single-sampled (multisampling is not supported here)",
                  t->label.c_str(), t->samples);
    }
    DkImageLayoutMaker m;
    dkImageLayoutMakerDefaults(&m, R.device);
    m.type = d.dimension == WGPUTextureDimension_3D ? DkImageType_3D
             : t->layers > 1                         ? DkImageType_2DArray
                                                     : DkImageType_2D;
    m.format = f.format;
    m.dimensions[0] = t->width;
    m.dimensions[1] = t->height;
    m.dimensions[2] = m.type == DkImageType_2D ? 0 : t->layers;
    m.mipLevels = t->mips;
    const bool render = (d.usage & WGPUTextureUsage_RenderAttachment) != 0;
    if (render && f.canRender) m.flags |= DkImageFlags_UsageRender;
    if (f.can2d) m.flags |= DkImageFlags_Usage2DEngine;
    if (render && (f.depth ? g_depthCompression : g_compression)) m.flags |= DkImageFlags_HwCompression;
    t->renderTarget = render && f.canRender;
    t->hwCompression = (m.flags & DkImageFlags_HwCompression) != 0;
    swdk::image_tile_size_fix(m, f.compressed ? (t->height + f.blockH - 1) / f.blockH : t->height);
    DkImageLayout layout;
    dkImageLayoutInitialize(&layout, &m);
    t->mem = swdk::image_alloc(uint32_t(dkImageLayoutGetSize(&layout)), dkImageLayoutGetAlignment(&layout));
    dkImageInitialize(&t->image, &layout, t->mem.block, t->mem.offset);
    t->valid = true;
    return t;
}

}  // namespace

// The deko3d format and block layout for a WebGPU format, and whether it can be rendered to or used by the
// 2D engine.
FormatInfo format_info(WGPUTextureFormat f) {
    FormatInfo i;
    auto plain = [&](DkImageFormat fmt, uint8_t bytes, bool canRender = true, bool can2d = true) {
        i.format = fmt;
        i.blockBytes = bytes;
        i.canRender = canRender;
        i.can2d = can2d;
    };
    auto depth = [&](DkImageFormat fmt, uint8_t bytes) {
        plain(fmt, bytes, true, false);
        i.depth = true;
    };
    auto block = [&](DkImageFormat fmt, uint8_t w, uint8_t h, uint8_t bytes) {
        i.format = fmt;
        i.blockW = w;
        i.blockH = h;
        i.blockBytes = bytes;
        i.compressed = true;
    };
    switch (f) {
    case WGPUTextureFormat_R8Unorm: plain(DkImageFormat_R8_Unorm, 1); break;
    case WGPUTextureFormat_R8Snorm: plain(DkImageFormat_R8_Snorm, 1); break;
    case WGPUTextureFormat_R8Uint: plain(DkImageFormat_R8_Uint, 1, true, false); break;
    case WGPUTextureFormat_R8Sint: plain(DkImageFormat_R8_Sint, 1, true, false); break;
    case WGPUTextureFormat_R16Unorm: plain(DkImageFormat_R16_Unorm, 2); break;
    case WGPUTextureFormat_R16Snorm: plain(DkImageFormat_R16_Snorm, 2); break;
    case WGPUTextureFormat_R16Uint: plain(DkImageFormat_R16_Uint, 2, true, false); break;
    case WGPUTextureFormat_R16Sint: plain(DkImageFormat_R16_Sint, 2, true, false); break;
    case WGPUTextureFormat_R16Float: plain(DkImageFormat_R16_Float, 2); break;
    case WGPUTextureFormat_RG8Unorm: plain(DkImageFormat_RG8_Unorm, 2); break;
    case WGPUTextureFormat_RG8Snorm: plain(DkImageFormat_RG8_Snorm, 2); break;
    case WGPUTextureFormat_RG8Uint: plain(DkImageFormat_RG8_Uint, 2, true, false); break;
    case WGPUTextureFormat_RG8Sint: plain(DkImageFormat_RG8_Sint, 2, true, false); break;
    case WGPUTextureFormat_R32Float: plain(DkImageFormat_R32_Float, 4); break;
    case WGPUTextureFormat_R32Uint: plain(DkImageFormat_R32_Uint, 4, true, false); break;
    case WGPUTextureFormat_R32Sint: plain(DkImageFormat_R32_Sint, 4, true, false); break;
    case WGPUTextureFormat_RG16Unorm: plain(DkImageFormat_RG16_Unorm, 4); break;
    case WGPUTextureFormat_RG16Snorm: plain(DkImageFormat_RG16_Snorm, 4); break;
    case WGPUTextureFormat_RG16Uint: plain(DkImageFormat_RG16_Uint, 4, true, false); break;
    case WGPUTextureFormat_RG16Sint: plain(DkImageFormat_RG16_Sint, 4, true, false); break;
    case WGPUTextureFormat_RG16Float: plain(DkImageFormat_RG16_Float, 4); break;
    case WGPUTextureFormat_RGBA8Unorm: plain(DkImageFormat_RGBA8_Unorm, 4); break;
    case WGPUTextureFormat_RGBA8UnormSrgb: plain(DkImageFormat_RGBA8_Unorm_sRGB, 4); break;
    case WGPUTextureFormat_RGBA8Snorm: plain(DkImageFormat_RGBA8_Snorm, 4); break;
    case WGPUTextureFormat_RGBA8Uint: plain(DkImageFormat_RGBA8_Uint, 4, true, false); break;
    case WGPUTextureFormat_RGBA8Sint: plain(DkImageFormat_RGBA8_Sint, 4, true, false); break;
    case WGPUTextureFormat_BGRA8Unorm: plain(DkImageFormat_BGRA8_Unorm, 4); break;
    case WGPUTextureFormat_BGRA8UnormSrgb: plain(DkImageFormat_BGRA8_Unorm_sRGB, 4); break;
    case WGPUTextureFormat_RGB10A2Uint: plain(DkImageFormat_RGB10A2_Uint, 4, true, false); break;
    case WGPUTextureFormat_RGB10A2Unorm: plain(DkImageFormat_RGB10A2_Unorm, 4); break;
    case WGPUTextureFormat_RG11B10Ufloat: plain(DkImageFormat_RG11B10_Float, 4); break;
    case WGPUTextureFormat_RGB9E5Ufloat: plain(DkImageFormat_E5BGR9_Float, 4, false, true); break;
    case WGPUTextureFormat_RG32Float: plain(DkImageFormat_RG32_Float, 8); break;
    case WGPUTextureFormat_RG32Uint: plain(DkImageFormat_RG32_Uint, 8, true, false); break;
    case WGPUTextureFormat_RG32Sint: plain(DkImageFormat_RG32_Sint, 8, true, false); break;
    case WGPUTextureFormat_RGBA16Unorm: plain(DkImageFormat_RGBA16_Unorm, 8); break;
    case WGPUTextureFormat_RGBA16Snorm: plain(DkImageFormat_RGBA16_Snorm, 8); break;
    case WGPUTextureFormat_RGBA16Uint: plain(DkImageFormat_RGBA16_Uint, 8, true, false); break;
    case WGPUTextureFormat_RGBA16Sint: plain(DkImageFormat_RGBA16_Sint, 8, true, false); break;
    case WGPUTextureFormat_RGBA16Float: plain(DkImageFormat_RGBA16_Float, 8); break;
    case WGPUTextureFormat_RGBA32Float: plain(DkImageFormat_RGBA32_Float, 16); break;
    case WGPUTextureFormat_RGBA32Uint: plain(DkImageFormat_RGBA32_Uint, 16, true, false); break;
    case WGPUTextureFormat_RGBA32Sint: plain(DkImageFormat_RGBA32_Sint, 16, true, false); break;
    case WGPUTextureFormat_Stencil8: depth(DkImageFormat_S8, 1); break;
    case WGPUTextureFormat_Depth16Unorm: depth(DkImageFormat_Z16, 2); break;
    case WGPUTextureFormat_Depth24Plus: depth(DkImageFormat_Z24X8, 4); break;
    case WGPUTextureFormat_Depth24PlusStencil8: depth(DkImageFormat_Z24S8, 4); break;
    case WGPUTextureFormat_Depth32Float: depth(DkImageFormat_ZF32, 4); break;
    case WGPUTextureFormat_Depth32FloatStencil8: depth(DkImageFormat_ZF32_X24S8, 8); break;
    case WGPUTextureFormat_BC1RGBAUnorm: block(DkImageFormat_RGBA_BC1, 4, 4, 8); break;
    case WGPUTextureFormat_BC1RGBAUnormSrgb: block(DkImageFormat_RGBA_BC1_sRGB, 4, 4, 8); break;
    case WGPUTextureFormat_BC2RGBAUnorm: block(DkImageFormat_RGBA_BC2, 4, 4, 16); break;
    case WGPUTextureFormat_BC2RGBAUnormSrgb: block(DkImageFormat_RGBA_BC2_sRGB, 4, 4, 16); break;
    case WGPUTextureFormat_BC3RGBAUnorm: block(DkImageFormat_RGBA_BC3, 4, 4, 16); break;
    case WGPUTextureFormat_BC3RGBAUnormSrgb: block(DkImageFormat_RGBA_BC3_sRGB, 4, 4, 16); break;
    case WGPUTextureFormat_BC4RUnorm: block(DkImageFormat_R_BC4_Unorm, 4, 4, 8); break;
    case WGPUTextureFormat_BC4RSnorm: block(DkImageFormat_R_BC4_Snorm, 4, 4, 8); break;
    case WGPUTextureFormat_BC5RGUnorm: block(DkImageFormat_RG_BC5_Unorm, 4, 4, 16); break;
    case WGPUTextureFormat_BC5RGSnorm: block(DkImageFormat_RG_BC5_Snorm, 4, 4, 16); break;
    case WGPUTextureFormat_BC6HRGBUfloat: block(DkImageFormat_RGBA_BC6H_UF16_Float, 4, 4, 16); break;
    case WGPUTextureFormat_BC6HRGBFloat: block(DkImageFormat_RGBA_BC6H_SF16_Float, 4, 4, 16); break;
    case WGPUTextureFormat_BC7RGBAUnorm: block(DkImageFormat_RGBA_BC7_Unorm, 4, 4, 16); break;
    case WGPUTextureFormat_BC7RGBAUnormSrgb: block(DkImageFormat_RGBA_BC7_Unorm_sRGB, 4, 4, 16); break;
    case WGPUTextureFormat_ASTC4x4Unorm: block(DkImageFormat_RGBA_ASTC_4x4, 4, 4, 16); break;
    case WGPUTextureFormat_ASTC4x4UnormSrgb: block(DkImageFormat_RGBA_ASTC_4x4_sRGB, 4, 4, 16); break;
    case WGPUTextureFormat_ASTC5x4Unorm: block(DkImageFormat_RGBA_ASTC_5x4, 5, 4, 16); break;
    case WGPUTextureFormat_ASTC5x4UnormSrgb: block(DkImageFormat_RGBA_ASTC_5x4_sRGB, 5, 4, 16); break;
    case WGPUTextureFormat_ASTC5x5Unorm: block(DkImageFormat_RGBA_ASTC_5x5, 5, 5, 16); break;
    case WGPUTextureFormat_ASTC5x5UnormSrgb: block(DkImageFormat_RGBA_ASTC_5x5_sRGB, 5, 5, 16); break;
    case WGPUTextureFormat_ASTC6x5Unorm: block(DkImageFormat_RGBA_ASTC_6x5, 6, 5, 16); break;
    case WGPUTextureFormat_ASTC6x5UnormSrgb: block(DkImageFormat_RGBA_ASTC_6x5_sRGB, 6, 5, 16); break;
    case WGPUTextureFormat_ASTC6x6Unorm: block(DkImageFormat_RGBA_ASTC_6x6, 6, 6, 16); break;
    case WGPUTextureFormat_ASTC6x6UnormSrgb: block(DkImageFormat_RGBA_ASTC_6x6_sRGB, 6, 6, 16); break;
    case WGPUTextureFormat_ASTC8x5Unorm: block(DkImageFormat_RGBA_ASTC_8x5, 8, 5, 16); break;
    case WGPUTextureFormat_ASTC8x5UnormSrgb: block(DkImageFormat_RGBA_ASTC_8x5_sRGB, 8, 5, 16); break;
    case WGPUTextureFormat_ASTC8x6Unorm: block(DkImageFormat_RGBA_ASTC_8x6, 8, 6, 16); break;
    case WGPUTextureFormat_ASTC8x6UnormSrgb: block(DkImageFormat_RGBA_ASTC_8x6_sRGB, 8, 6, 16); break;
    case WGPUTextureFormat_ASTC8x8Unorm: block(DkImageFormat_RGBA_ASTC_8x8, 8, 8, 16); break;
    case WGPUTextureFormat_ASTC8x8UnormSrgb: block(DkImageFormat_RGBA_ASTC_8x8_sRGB, 8, 8, 16); break;
    case WGPUTextureFormat_ASTC10x5Unorm: block(DkImageFormat_RGBA_ASTC_10x5, 10, 5, 16); break;
    case WGPUTextureFormat_ASTC10x5UnormSrgb: block(DkImageFormat_RGBA_ASTC_10x5_sRGB, 10, 5, 16); break;
    case WGPUTextureFormat_ASTC10x6Unorm: block(DkImageFormat_RGBA_ASTC_10x6, 10, 6, 16); break;
    case WGPUTextureFormat_ASTC10x6UnormSrgb: block(DkImageFormat_RGBA_ASTC_10x6_sRGB, 10, 6, 16); break;
    case WGPUTextureFormat_ASTC10x8Unorm: block(DkImageFormat_RGBA_ASTC_10x8, 10, 8, 16); break;
    case WGPUTextureFormat_ASTC10x8UnormSrgb: block(DkImageFormat_RGBA_ASTC_10x8_sRGB, 10, 8, 16); break;
    case WGPUTextureFormat_ASTC10x10Unorm: block(DkImageFormat_RGBA_ASTC_10x10, 10, 10, 16); break;
    case WGPUTextureFormat_ASTC10x10UnormSrgb: block(DkImageFormat_RGBA_ASTC_10x10_sRGB, 10, 10, 16); break;
    case WGPUTextureFormat_ASTC12x10Unorm: block(DkImageFormat_RGBA_ASTC_12x10, 12, 10, 16); break;
    case WGPUTextureFormat_ASTC12x10UnormSrgb: block(DkImageFormat_RGBA_ASTC_12x10_sRGB, 12, 10, 16); break;
    case WGPUTextureFormat_ASTC12x12Unorm: block(DkImageFormat_RGBA_ASTC_12x12, 12, 12, 16); break;
    case WGPUTextureFormat_ASTC12x12UnormSrgb: block(DkImageFormat_RGBA_ASTC_12x12_sRGB, 12, 12, 16); break;
    default: break;
    }
    return i;
}

Tex* find_texture(WGPUTexture t) { return find_live(g_textures, g_texEpoch, t); } // RL-NX (Stage101)
View* find_view(WGPUTextureView v) { return find_live(g_views, g_viewEpoch, v); } // RL-NX (Stage101)
Samp* find_sampler(WGPUSampler s) { return find_live(g_samplers, g_sampEpoch, s); } // RL-NX (Stage101)

// The view's image descriptor slot, written on first use; the empty texture's slot if it has none.
uint32_t view_slot_slow(View* v) {
    if (!v || !v->tex || !v->tex->valid) return swdk::kEmptyImage;
    if (v->slot == 0) {
        const uint32_t slot = swdk::image_slot_alloc();
        if (slot == 0) return swdk::kEmptyImage;
        v->view.pImage = &v->tex->image;
        swdk::write_image_view_descriptor(slot, v->view);
        v->slot = slot;
    }
    return v->slot;
}

// The combined image + sampler handle a shader binds.
// RL-NX (Stage135): Cache sampler descriptor slot on Samp (validated against sampler_eviction_epoch).
DkResHandle texture_handle(View* v, Samp* s) {
    const uint32_t image = view_slot(v);
    uint32_t sampler = uint32_t(swdk::kSamplerNearestClamp);
    if (s) {
        const uint64_t ep = swdk::sampler_eviction_epoch();
        if (s->cachedSlot != UINT32_MAX && s->cachedEpoch == ep) [[likely]] {
            sampler = s->cachedSlot;
        } else {
            sampler = swdk::sampler_slot(s->sampler, s->key);
            s->cachedSlot = sampler;
            s->cachedEpoch = ep;
        }
    }
    return dkMakeTextureHandle(image, sampler);
}

// RL-NX (Stage164): Render-worker-only 5 KB L1D-resident cross-frame handle cache (4 KB view + 1 KB sampler).
// Bypasses find_live<View>, View* deref, Tex* deref, find_live<Samp>, and g_mutex on Core 2 DirectTexSet draws.
// Zero-UAF invariant: a View's slot is immutable while alive and drop() bumps g_viewEpoch.erase before destroy().
DkResHandle fast_texture_handle(WGPUTextureView v, WGPUSampler s) {
    uint32_t imgSlot = swdk::kEmptyImage;
    if (v != nullptr) [[likely]] {
        struct ImgEntry { WGPUTextureView h; uint32_t slot; uint32_t pad; };
        // RL-NX (Stage166): 256x2-way (512 entries, 8 KB) avoids capacity misses on >256-view Hoth frames.
        static ImgEntry s_imgCache[256][2]{};
        static uint8_t s_imgNext[256]{};
        static uint64_t s_imgEraseEp = 0;
        const uint64_t ep = g_viewEpoch.erase.load(std::memory_order_acquire);
        if (ep != s_imgEraseEp) [[unlikely]] {
            std::memset(s_imgCache, 0, sizeof(s_imgCache));
            s_imgEraseEp = ep;
        }
        const uintptr_t bits = reinterpret_cast<uintptr_t>(v);
        const size_t setIdx = ((bits >> 5) ^ (bits >> 14)) & 255u;
        auto& set = s_imgCache[setIdx];
        if (set[0].h == v) [[likely]] {
            imgSlot = set[0].slot;
            s_imgNext[setIdx] = 1u;
        } else if (set[1].h == v) [[likely]] {
            imgSlot = set[1].slot;
            s_imgNext[setIdx] = 0u;
        } else {
            imgSlot = view_slot(find_view(v));
            if (imgSlot != swdk::kEmptyImage) [[likely]] {
                const uint8_t victim = (set[0].h == nullptr) ? 0u : ((set[1].h == nullptr) ? 1u : s_imgNext[setIdx]);
                set[victim].h = v;
                set[victim].slot = imgSlot;
                s_imgNext[setIdx] = static_cast<uint8_t>(victim ^ 1u);
            }
        }
    }
    uint32_t smpSlot = uint32_t(swdk::kSamplerNearestClamp);
    if (s != nullptr) [[likely]] {
        struct SmpEntry { WGPUSampler h; uint32_t slot; uint32_t pad; };
        static SmpEntry s_smpCache[64]{};
        static uint64_t s_smpEraseEp = 0;
        static uint64_t s_smpEvictEp = UINT64_MAX;
        const uint64_t eraseEp = g_sampEpoch.erase.load(std::memory_order_acquire);
        const uint64_t evictEp = swdk::sampler_eviction_epoch();
        if (eraseEp != s_smpEraseEp || evictEp != s_smpEvictEp) [[unlikely]] {
            std::memset(s_smpCache, 0, sizeof(s_smpCache));
            s_smpEraseEp = eraseEp;
            s_smpEvictEp = evictEp;
        }
        const uintptr_t bits = reinterpret_cast<uintptr_t>(s);
        const size_t idx = ((bits >> 5) ^ (bits >> 11)) & 63u;
        auto& e = s_smpCache[idx];
        if (e.h == s) [[likely]] {
            smpSlot = e.slot;
        } else {
            if (Samp* sp = find_sampler(s)) {
                if (sp->cachedSlot != UINT32_MAX && sp->cachedEpoch == evictEp) [[likely]] {
                    smpSlot = sp->cachedSlot;
                } else {
                    smpSlot = swdk::sampler_slot(sp->sampler, sp->key);
                    const uint64_t newEvictEp = swdk::sampler_eviction_epoch();
                    sp->cachedSlot = smpSlot;
                    sp->cachedEpoch = newEvictEp;
                    if (newEvictEp != evictEp) {
                        std::memset(s_smpCache, 0, sizeof(s_smpCache));
                        s_smpEvictEp = newEvictEp;
                    }
                }
                e.h = s;
                e.slot = smpSlot;
            }
        }
    }
    return dkMakeTextureHandle(imgSlot, smpSlot);
}

// Render worker, each frame: returns the descriptor slots of views released on other threads.
void objects_frame_start() {
    std::vector<uint32_t> slots;
    {
        std::lock_guard<std::mutex> lock(g_slotMutex);
        slots.swap(g_freedSlots);
    }
    for (uint32_t s : slots) swdk::image_slot_free(s);
}

// A view of one mip level (for copies and render targets).
DkImageView level_view(Tex* t, uint32_t level) {
    DkImageView v;
    dkImageViewDefaults(&v, &t->image);
    v.mipLevelOffset = uint8_t(level);
    return v;
}

// Counts of live objects and image memory, for the statistics lines.
// RL-NX (Stage171): everything alive, for the "texture memory" log line
extern "C" void rlnxLiveObjects(uint64_t out[3]) {
    std::lock_guard<std::mutex> lock(g_mutex);
    out[0] = g_stats.textures;
    out[1] = g_stats.imageBytes;
    out[2] = g_stats.bindGroups;
}
// RL-NX (Stage171): R2_TEXMEM_LOG only: live images grouped by label, size and reference count, biggest groups first
extern "C" void rlnxLogLiveImages() {
    struct Group { uint64_t bytes = 0; uint32_t count = 0, firstId = UINT32_MAX, lastId = 0; };
    std::map<std::string, Group> groups;
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        std::unordered_map<const Tex*, int> views;  // references its live views hold together
        for (const auto& [h, v] : g_views) if (v->tex) views[v->tex] += v->refs.load(std::memory_order_relaxed);
        for (const auto& [h, t] : g_textures) {
            char key[160];
            snprintf(key, sizeof key, "%s %ux%u fmt %d refs %d view refs %d", t->label.c_str(), t->width, t->height,
                     int(t->format), t->refs.load(std::memory_order_relaxed), views[t]);
            Group& g = groups[key];
            g.bytes += t->mem.size; g.count++;
            g.firstId = std::min(g.firstId, t->id); g.lastId = std::max(g.lastId, t->id);
        }
    }
    std::vector<std::pair<std::string, Group>> list(groups.begin(), groups.end());
    std::sort(list.begin(), list.end(), [](const auto& a, const auto& b) { return a.second.bytes > b.second.bytes; });
    for (size_t i = 0; i < list.size() && i < 16; i++)
        dklog("live images: %u x [%s] %u KiB, ids %u-%u", list[i].second.count, list[i].first.c_str(),
              unsigned(list[i].second.bytes >> 10), list[i].second.firstId, list[i].second.lastId);
}
ObjectStats object_stats() {
    std::lock_guard<std::mutex> lock(g_mutex);
    return g_stats;
}

}  // namespace aurora::gfx::dk

using namespace aurora::gfx::dk;

extern "C" {

// Creation wrappers: call Dawn, then build the shadow outside the API lock. Dawn may hand out an address it
// used before, so an existing map entry is replaced.
// RL-NX (Stage135): Perform GPU image allocation (make_texture) outside kartpad_deko_object_mutex(),
// matching Stage133's CreateBuffer optimization to eliminate R1/R2 svcArbitrateLock contention.
WGPUTexture __wrap_wgpuDeviceCreateTexture(WGPUDevice device, WGPUTextureDescriptor const* descriptor) {
    WGPUTexture t;
    {
        std::lock_guard<std::recursive_mutex> apiLock(kartpad_deko_object_mutex());
        t = __real_wgpuDeviceCreateTexture(device, descriptor);
    }
    if (t && descriptor && R.device) {
        Tex* shadow = make_texture(t, *descriptor);
        std::lock_guard<std::mutex> lock(g_mutex);
        auto [it, inserted] = g_textures.emplace(t, shadow);
        g_texEpoch.insert.fetch_add(1, std::memory_order_release); // RL-NX (Stage127): Invalidate negative TLS cache only.
        if (!inserted) { it->second = shadow; g_texEpoch.erase.fetch_add(1, std::memory_order_release); }  // RL-NX (Stage101/127)
        g_stats.textures++;
        g_stats.texturesCreated++;
        if (shadow->valid) g_stats.imageBytes += shadow->mem.size;
    }
    return t;
}

void __wrap_wgpuTextureAddRef(WGPUTexture texture) {
    // RL-NX (Stage101): lock-free TLS find_live avoids g_mutex contention on hot AddRef/Release.
    if (Tex* t = find_live(g_textures, g_texEpoch, texture)) t->refs.fetch_add(1, std::memory_order_relaxed);
    __real_wgpuTextureAddRef(texture);
}

void __wrap_wgpuTextureRelease(WGPUTexture texture) {
    if (Tex* t = find_live(g_textures, g_texEpoch, texture); t && release_not_last(t)) {
        __real_wgpuTextureRelease(texture);
        return;
    }
    std::lock_guard<std::recursive_mutex> apiLock(kartpad_deko_object_mutex());
    if (Tex* t = find(g_textures, texture)) release_tex(t);
    __real_wgpuTextureRelease(texture);
}

// A view: mip range, optional format reinterpretation, array layers, stencil aspect and swizzle.
WGPUTextureView __wrap_wgpuTextureCreateView(WGPUTexture texture, WGPUTextureViewDescriptor const* d) {
    std::lock_guard<std::recursive_mutex> apiLock(kartpad_deko_object_mutex());
    WGPUTextureView v = __real_wgpuTextureCreateView(texture, d);
    Tex* t = find(g_textures, texture);
    if (!v || !t) return v;
    // Dawn caches both default and descriptor-equivalent texture views. Each
    // CreateView result owns a reference to the same native view, including its
    // descriptor slot and the single reference it holds on its parent texture.
    if (View* existing = find(g_views, v)) {
        existing->refs.fetch_add(1, std::memory_order_relaxed);
        return v;
    }
    auto* view = new View;
    view->handle = v;
    view->tex = t;
    t->refs.fetch_add(1, std::memory_order_relaxed);
    dkImageViewDefaults(&view->view, &t->image);
    const uint32_t base = d ? d->baseMipLevel : 0;
    uint32_t count = d && d->mipLevelCount != WGPU_MIP_LEVEL_COUNT_UNDEFINED ? d->mipLevelCount : t->mips - base;
    count = std::min(count, t->mips > base ? t->mips - base : 1u);
    view->baseMip = base;
    view->mipCount = count;
    view->view.mipLevelOffset = uint8_t(base);
    view->view.mipLevelCount = uint8_t(count);
    if (d && d->format != WGPUTextureFormat_Undefined && d->format != t->wformat) {
        const FormatInfo f = format_info(d->format);
        if (f.format != DkImageFormat_None) view->view.format = f.format;
    }
    if (d && d->arrayLayerCount != WGPU_ARRAY_LAYER_COUNT_UNDEFINED && t->layers > 1) {
        view->view.layerOffset = uint16_t(d->baseArrayLayer);
        view->view.layerCount = uint16_t(d->arrayLayerCount);
        if (d->dimension == WGPUTextureViewDimension_2D) view->view.type = DkImageType_2D;
    }
    if (d && d->aspect == WGPUTextureAspect_StencilOnly) view->view.dsSource = DkDsSource_Stencil;
    for (const WGPUChainedStruct* c = d ? d->nextInChain : nullptr; c; c = c->next) {
        if (c->sType == WGPUSType_TextureComponentSwizzleDescriptor) {
            const auto* s = reinterpret_cast<const WGPUTextureComponentSwizzleDescriptor*>(c);
            view->view.swizzle[0] = swizzle_of(s->swizzle.r, DkImageSwizzle_Red);
            view->view.swizzle[1] = swizzle_of(s->swizzle.g, DkImageSwizzle_Green);
            view->view.swizzle[2] = swizzle_of(s->swizzle.b, DkImageSwizzle_Blue);
            view->view.swizzle[3] = swizzle_of(s->swizzle.a, DkImageSwizzle_Alpha);
        }
    }
    std::lock_guard<std::mutex> lock(g_mutex);
    g_views[v] = view;
    g_viewEpoch.insert.fetch_add(1, std::memory_order_release); // RL-NX (Stage127): Invalidate negative TLS cache only.
    g_stats.views++;
    return v;
}

void __wrap_wgpuTextureViewAddRef(WGPUTextureView view) {
    // RL-NX (Stage101): lock-free TLS find_live.
    if (View* v = find_live(g_views, g_viewEpoch, view)) v->refs.fetch_add(1, std::memory_order_relaxed);
    __real_wgpuTextureViewAddRef(view);
}

void __wrap_wgpuTextureViewRelease(WGPUTextureView view) {
    if (View* v = find_live(g_views, g_viewEpoch, view); v && release_not_last(v)) {
        __real_wgpuTextureViewRelease(view);
        return;
    }
    std::lock_guard<std::recursive_mutex> apiLock(kartpad_deko_object_mutex());
    if (View* v = find(g_views, view)) release_view(v);
    __real_wgpuTextureViewRelease(view);
}

// A sampler as a DkSampler plus a hash of it, used to share descriptor slots between equal samplers.
WGPUSampler __wrap_wgpuDeviceCreateSampler(WGPUDevice device, WGPUSamplerDescriptor const* d) {
    std::lock_guard<std::recursive_mutex> apiLock(kartpad_deko_object_mutex());
    WGPUSampler s = __real_wgpuDeviceCreateSampler(device, d);
    if (!s || !R.device) return s;
    // Dawn interns sampler descriptors. A cache hit is another owned reference,
    // not a new shadow replacing the object still held by earlier callers.
    if (Samp* existing = find(g_samplers, s)) {
        existing->refs.fetch_add(1, std::memory_order_relaxed);
        return s;
    }
    auto* samp = new Samp;
    samp->handle = s;
    DkSampler& k = samp->sampler;
    memset(&k, 0, sizeof k);  // (the key hashes its bytes, padding included)
    dkSamplerDefaults(&k);
    WGPUSamplerDescriptor def = WGPU_SAMPLER_DESCRIPTOR_INIT;
    const WGPUSamplerDescriptor& sd = d ? *d : def;
    k.wrapMode[0] = wrap_of(sd.addressModeU);
    k.wrapMode[1] = wrap_of(sd.addressModeV);
    k.wrapMode[2] = wrap_of(sd.addressModeW);
    k.magFilter = sd.magFilter == WGPUFilterMode_Linear ? DkFilter_Linear : DkFilter_Nearest;
    k.minFilter = sd.minFilter == WGPUFilterMode_Linear ? DkFilter_Linear : DkFilter_Nearest;
    k.mipFilter = sd.mipmapFilter == WGPUMipmapFilterMode_Linear ? DkMipFilter_Linear : DkMipFilter_Nearest;
    // deko3d raises the max to the min when min > max where GL's state tracker swaps them (SwitchWakerHD
    // descriptors.cpp): keep them ordered
    k.lodClampMin = std::min(sd.lodMinClamp, sd.lodMaxClamp);
    k.lodClampMax = std::max(sd.lodMinClamp, sd.lodMaxClamp);
    k.maxAnisotropy = float(std::max<uint16_t>(sd.maxAnisotropy, 1));
    if (sd.compare != WGPUCompareFunction_Undefined) {
        k.compareEnable = true;
        k.compareOp = DkCompareOp(DkCompareOp_Never + (int(sd.compare) - int(WGPUCompareFunction_Never)));
    }
    samp->key = fnv_bytes(&k, sizeof k);
    std::lock_guard<std::mutex> lock(g_mutex);
    g_samplers[s] = samp;
    g_sampEpoch.insert.fetch_add(1, std::memory_order_release); // RL-NX (Stage127): Invalidate negative TLS cache only.
    g_stats.samplers++;
    return s;
}

void __wrap_wgpuSamplerAddRef(WGPUSampler sampler) {
    // RL-NX (Stage101): lock-free TLS find_live.
    if (Samp* s = find_live(g_samplers, g_sampEpoch, sampler)) s->refs.fetch_add(1, std::memory_order_relaxed);
    __real_wgpuSamplerAddRef(sampler);
}

void __wrap_wgpuSamplerRelease(WGPUSampler sampler) {
    if (Samp* s = find_live(g_samplers, g_sampEpoch, sampler); s && release_not_last(s)) {
        __real_wgpuSamplerRelease(sampler);
        return;
    }
    std::lock_guard<std::recursive_mutex> apiLock(kartpad_deko_object_mutex());
    if (Samp* s = find(g_samplers, sampler)) release_sampler(s);
    __real_wgpuSamplerRelease(sampler);
}

// Bind groups get two records: the command adapter's (buffers and all entries, backend_objects.cpp) and
// this one, which holds references on the group's views and samplers.
WGPUBindGroup __wrap_wgpuDeviceCreateBindGroup(WGPUDevice device, WGPUBindGroupDescriptor const* d) {
    std::lock_guard<std::recursive_mutex> apiLock(kartpad_deko_object_mutex());
    WGPUBindGroup g = __real_wgpuDeviceCreateBindGroup(device, d);
    if (!g || !d || !R.device) return g;
    kartpad_deko_group_create(g, d);
    auto* group = new BindGroup;
    group->handle = g;
    group->entries.reserve(d->entryCount); // SFA-NX: one allocation, not push_back growth (heap line sites)
    for (size_t i = 0; i < d->entryCount; i++) {
        const WGPUBindGroupEntry& e = d->entries[i];
        if (!e.textureView && !e.sampler) continue;
        BindGroup::Entry entry;
        entry.binding = e.binding;
        entry.view = find(g_views, e.textureView);
        entry.sampler = find(g_samplers, e.sampler);
        // the bind group holds its views and samplers as Dawn's does
        if (entry.view) entry.view->refs.fetch_add(1, std::memory_order_relaxed);
        if (entry.sampler) entry.sampler->refs.fetch_add(1, std::memory_order_relaxed);
        group->entries.push_back(entry);
    }
    std::lock_guard<std::mutex> lock(g_mutex);
    g_bindGroups[g] = group;
    g_bgEpoch.insert.fetch_add(1, std::memory_order_release); // RL-NX (Stage127): Invalidate negative TLS cache only.
    g_stats.bindGroups++;
    return g;
}

// RL-NX (Stage101): Bind group non-last AddRef/Release is lock-free via dk::BindGroup::refs;
// kd::groups entry shares the exact same lifetime and is erased only on the last release.
void __wrap_wgpuBindGroupAddRef(WGPUBindGroup group) {
    if (BindGroup* g = find_live(g_bindGroups, g_bgEpoch, group)) {
        g->refs.fetch_add(1, std::memory_order_relaxed);
        __real_wgpuBindGroupAddRef(group);
        return;
    }
    std::lock_guard<std::recursive_mutex> apiLock(kartpad_deko_object_mutex());
    kartpad_deko_group_ref(group, 1);
    __real_wgpuBindGroupAddRef(group);
}

void __wrap_wgpuBindGroupRelease(WGPUBindGroup group) {
    if (BindGroup* g = find_live(g_bindGroups, g_bgEpoch, group); g && release_not_last(g)) {
        __real_wgpuBindGroupRelease(group);
        return;
    }
    std::lock_guard<std::recursive_mutex> apiLock(kartpad_deko_object_mutex());
    if (BindGroup* g = find(g_bindGroups, group)) {
        if (release_bind_group(g)) kartpad_deko_group_destroy(group);
    } else {
        kartpad_deko_group_ref(group, -1);
    }
    __real_wgpuBindGroupRelease(group);
}

}  // extern "C"
