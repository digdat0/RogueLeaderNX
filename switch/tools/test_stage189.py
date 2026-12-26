"""RL-NX Stage 189: a ground strip drawn for a shadow is cut to the part under the shadow picture. Whatever is left out must lie
wholly outside the picture for both of its projections, and what stays must keep every triangle's winding."""
from pathlib import Path
import subprocess
import tempfile

root = Path(__file__).resolve().parents[2]
code = r"""
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <random>
#include <vector>
#include "extern/aurora/lib/gx/shadow_cut.hpp"
using namespace rlnx::shadowcut;
#define CHECK(x) do { if (!(x)) { printf("line %d: %s\n", __LINE__, #x); return 1; } } while (0)
static void mul(const float* a, const float* b, float* o) { // 3x4 * 3x4
  for (int r = 0; r < 3; ++r) for (int c = 0; c < 4; ++c)
    o[r * 4 + c] = a[r * 4] * b[c] + a[r * 4 + 1] * b[4 + c] + a[r * 4 + 2] * b[8 + c] + (c == 3 ? a[r * 4 + 3] : 0.f);
}
int main() {
  std::mt19937 rng(189);
  auto u = [&](float a, float b) { return std::uniform_real_distribution<float>(a, b)(rng); };
  unsigned long long kept = 0, all = 0, blocks = 0;
  for (int round = 0; round < 3000; ++round) {
    // a camera (turn + shift), a sun direction (turn), a picture of some radius, the second 0.98 as wide
    auto turn = [&](float* m) {
      const float a = u(-3, 3), b = u(-1.4f, 1.4f), ca = cosf(a), sa = sinf(a), cb = cosf(b), sb = sinf(b);
      const float r[12] = {ca, 0, -sa, u(-50, 50), sa * sb, cb, ca * sb, u(-50, 50), sa * cb, -sb, ca * cb, u(-50, 50)};
      memcpy(m, r, 48);
    };
    float camera[12], view[12], pic[2][12];
    turn(camera); turn(view);
    const float radius = u(0.5f, 40.f);
    for (int i = 0; i < 2; ++i) {
      const float k = 0.5f / (radius * (i ? 0.98f : 1.f));
      const float scale[12] = {k, 0, 0, 0.5f, 0, -k, 0, 0.5f, 0, 0, 0, 1};
      mul(scale, view, pic[i]);
    }
    const float unit = 1.f / 16.f;
    const Projection p = compose(camera, pic[0], pic[1], unit);
    CHECK(p.ok);
    float whole[2][12];
    mul(pic[0], camera, whole[0]); mul(pic[1], camera, whole[1]);
    ++blocks;
    for (int strip = 0; strip < 8; ++strip) {
      const unsigned count = 4 + 2 * (rng() % 8);
      std::vector<uint8_t> codes(count);
      std::vector<float> st(count * 4);
      const float x0 = u(-600, 600), z0 = u(-600, 600);
      for (unsigned i = 0; i < count; ++i) {
        const float x = roundf(x0 + 128.f * float(i / 2)), y = roundf(u(-200, 200)), z = roundf(z0 + 128.f * float(i & 1));
        codes[i] = uint8_t(outside(p, x, y, z));
        for (int j = 0; j < 4; ++j) {
          const float* m = whole[j / 2] + (j & 1) * 4;
          st[i * 4 + j] = m[0] * x * unit + m[1] * y * unit + m[2] * z * unit + m[3];
        }
      }
      const Run run = touched(codes.data(), count);
      CHECK(run.count == 0 || (!(run.first & 1u) && run.count >= 3 && run.first + run.count <= count));
      all += count - 2; kept += run.count ? run.count - 2 : 0;
      for (unsigned i = 0; i + 2 < count; ++i) {
        if (run.count && i >= run.first && i + 3 <= run.first + run.count) continue;
        for (int j = 0; j < 2; ++j) { // left out: beyond one side in both projections, so only the clear edge would be read
          bool beyond = false;
          for (int side = 0; side < 4; ++side) {
            bool b = true;
            for (unsigned v = i; v < i + 3; ++v) {
              const float c = st[v * 4 + j * 2 + (side >> 1)];
              b = b && ((side & 1) ? c > 1.f : c < 0.f);
            }
            beyond = beyond || b;
          }
          CHECK(beyond);
        }
      }
    }
    // anything but the game's two concentric orthographic pictures is refused
    float bad[12];
    memcpy(bad, pic[1], 48); bad[3] += 0.05f; CHECK(!compose(camera, pic[0], bad, unit).ok);
    memcpy(bad, pic[0], 48); bad[10] = 0.1f; CHECK(!compose(camera, bad, pic[1], unit).ok);
    CHECK(!compose(camera, pic[1], pic[0], unit).ok); // the second one wider
    memset(bad, 0, 48); bad[11] = 1; CHECK(!compose(camera, bad, bad, unit).ok);
  }
  uint8_t in[8] = {}, out[8]; memset(out, 1, 8);
  CHECK(touched(in, 8).first == 0 && touched(in, 8).count == 8 && touched(out, 8).count == 0);
  uint8_t odd[8] = {1, 1, 1, 1, 1, 0, 1, 1}; // triangles 3, 4, 5 touch; the run starts at vertex 2
  CHECK(touched(odd, 8).first == 2 && touched(odd, 8).count == 6);
  CHECK(kept > all / 50 && kept < all);
  printf("%llu of %llu triangles kept\n", kept, all);
}
"""
with tempfile.TemporaryDirectory() as d:
    (Path(d) / "t.cpp").write_text(code, encoding="utf8")
    exe = Path(d) / "t.exe"
    subprocess.run(["g++", "-std=c++20", "-O2", "-I", str(root), str(Path(d) / "t.cpp"), "-o", str(exe)], check=True)
    r = subprocess.run([str(exe)], capture_output=True, text=True)
    assert r.returncode == 0, r.stdout + r.stderr
    print(r.stdout.strip())

# only the shadow loop marks its blocks, both sides of the mark are sent, and nothing else uses the register
hot = (root / "src/runtime/hle_hot_culling.cpp").read_text(encoding="utf8")
body = hot[hot.index("void hle_TerrainGrid1B8CHot"):]
body = body[:body.index("f_7FCC1B8C_orig(c);")]
assert "savedLr == 0x7FCC5F18u" in body and body.count("if (shadow) gxNativeFifoAppend(") == 2
assert body.index("kOn189, 5u") < body.index("while (s32(r25)") < body.index("kOff189, 5u")
cp = (root / "extern/aurora/lib/gx/command_processor.cpp").read_text(encoding="utf8")
assert "(g_gxState.bpRegCache[0x7D]&1u)&&op==0x98u&&draw_shadow_strip189(" in cp
bridge = (root / "src/runtime/gfx/gx_bridge.cpp").read_text(encoding="utf8")
assert "0x7D;" not in bridge
# the Core 2 test of Stage 188 is gone
for f in ("switch/src/perf_switch.cpp", "switch/src/perfmon_switch.cpp", "switch/pctest/pc_host.cpp"):
    assert "rlnxCore2Order" not in (root / f).read_text(encoding="utf8"), f
assert "svcSetThreadPriority(handle, 0x2C)" in (root / "switch/src/perf_switch.cpp").read_text(encoding="utf8")
print("Stage 189 ok")
