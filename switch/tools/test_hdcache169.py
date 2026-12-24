#!/usr/bin/env python3
# RL-NX (Stage169): the HD texture memory limit. Compiles the shipped cache functions (cut from texture_replacement.cpp)
# with stand-in types and runs random loads, uses and drops against the rules: a texture in use is never unloaded, the
# byte count stays exact, and the cache is at or under its budget unless everything left is in use.
import os, subprocess, tempfile
from pathlib import Path
R = Path(__file__).resolve().parents[2]
src = (R / "extern/aurora/lib/gfx/texture_replacement.cpp").read_text(encoding="utf-8")
def cut(a, b): i = src.index(a); return src[i:src.index(b, i)]
code = r'''
#include <atomic>
#include <algorithm>
#include <cstdio>
#include <cstdint>
#include <list>
#include <map>
#include <memory>
#include <random>
#include <vector>
#define __SWITCH__ 1
using ReplacementKey = int;
struct Tex { int format; struct { uint32_t width, height; } size; uint32_t mipCount; uint64_t bytes; };
namespace gfx { using TextureHandle = std::shared_ptr<Tex>; uint64_t g; }
static const Tex* sizing;
namespace gfx { uint64_t calc_texture_size(int, uint32_t w, uint32_t, uint32_t) { return uint64_t(w) << 10; } }
std::vector<uint64_t> dropped;
namespace gx::texture { void invalidate_replacement(uint64_t id) { dropped.push_back(id); } void invalidate_bindings() {} }
enum class Tier { Thumbnail, Full, Prefetch };
''' + cut("#ifdef __SWITCH__\n// RL-NX (Stage169): was 4 GiB", "constexpr uint64_t kReplacementWildcardTextureHash") \
    + cut("struct SelectedCache {", "struct EntryLoadSnapshot") + r'''
std::map<ReplacementKey, SelectedCache> s_cacheByKey;
std::list<ReplacementKey> s_replacementLru;
''' + cut("uint64_t s_replacementCacheBytes = 0;", "uint64_t s_nextRegistrationId") \
    + cut("void erase_cache_locked(const ReplacementKey& key) noexcept {", "const ReplacementEntry* select_entry(") + r'''
int main() {
  std::mt19937 rng(169); std::map<int, gfx::TextureHandle> used; size_t bad = 0, unloads = 0, over = 0;
  for (int n = 0; n < 400000; ++n) {
    const int key = int(rng() % 1200); const bool heavy = n / 40000 % 2;  // heavy: nearly everything stays in use
    if (rng() % 3) {
      auto it = s_cacheByKey.find(key);
      if (it != s_cacheByKey.end()) { touch_cached_replacement(it); if (heavy || rng() % 2) used[key] = it->second.handle; }
      else {
        auto h = std::make_shared<Tex>(); h->size.width = 64 + rng() % 1400; h->size.height = 1; dropped.clear();
        std::map<int, uint64_t> before; for (auto& [k, u] : used) if (s_cacheByKey.count(k)) before[k] = 1;
        cache_replacement_locked(key, uint64_t(key) + 1, h, Tier::Full);
        if (heavy || rng() % 2) used[key] = h;
        if (!s_cacheByKey.count(key)) ++bad;                       // the texture being added stays
        for (auto& [k, u] : before) if (!s_cacheByKey.count(k)) ++bad;  // one in use was unloaded
        unloads += dropped.size();
      }
    } else if (!used.empty() && !(heavy && rng() % 8)) { auto it = used.begin(); std::advance(it, rng() % used.size()); used.erase(it); }
    // sometimes a mission's worth is in use, sometimes nearly nothing
    if (n % 40000 == 39999) used.clear();
    if (n % 50 == 0) {
      uint64_t sum = 0; bool idle = false;
      for (auto& [k, c] : s_cacheByKey) { sum += c.bytes; }
      if (sum != s_replacementCacheBytes || s_replacementLru.size() != s_cacheByKey.size()) ++bad;
      evict_replacement_cache_if_needed();
      for (auto& [k, c] : s_cacheByKey) idle |= c.handle.use_count() == 1;
      if (s_replacementCacheBytes > kReplacementCacheBudgetBytes) { ++over; if (idle) ++bad; }
    }
  }
  printf("%zu unloads, %zu checks over budget with everything in use, %zu errors\n", unloads, over, bad);
  return bad != 0 || unloads < 1000 || over == 0;
}
'''
with tempfile.TemporaryDirectory() as t:
    c, exe = Path(t, "c.cpp"), Path(t, "c.exe"); c.write_text(code, encoding="utf-8")
    env = dict(os.environ, PATH=r"C:\msys64\ucrt64\bin;" + os.environ["PATH"])
    subprocess.run(["C:/msys64/ucrt64/bin/g++.exe", "-std=c++20", "-O2", "-D_GLIBCXX_ASSERTIONS", "-w", str(c), "-o", str(exe)], check=True, env=env)
    rc = subprocess.run([str(exe)], env=env, timeout=100).returncode
print("PASS" if rc == 0 else "FAIL"); raise SystemExit(rc)
