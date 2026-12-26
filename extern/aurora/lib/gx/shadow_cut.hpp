#pragma once
// RL-NX (Stage189): the part of a ground strip that a shadow picture can darken.
//
// The game lays an object's shadow on the ground by drawing every ground block the shadow touches a second time, whole,
// with the shadow picture projected on it (HeightDecalsDraw, 7FCC5B88). A Hoth soldier's shadow covers a few percent of its
// blocks; everywhere else the picture's clear edge is repeated (clamp) and the pixel is blended with alpha 0. Each soldier
// cost about 0.26 ms of GPU time that way. Triangles that lie wholly beyond one side of the picture change nothing.
//
// The picture coordinate is an affine function of the position (an orthographic projection), so a triangle's coordinates
// stay inside the hull of its corners': three corners beyond the same side mean the whole triangle is.
#include <cmath>
#include <cstdint>

namespace rlnx::shadowcut {
// slack around the picture for the GPU's rounding; the picture's own edge texel is clear as well (1/48 or 1/256)
constexpr float kMargin = 1.0f / 512.0f;

struct Projection { // raw position (x, y, z, 1) -> picture (s, t)
  float s[4], t[4];
  bool ok = false;
};

// camera: position matrix; first, second: the two picture matrices (the second a little narrower); rows of four floats.
// scale: 1 / (1 << frac) of the positions. Not ok: anything but the two concentric orthographic projections of the game.
inline Projection compose(const float* camera, const float* first, const float* second, float scale) {
  Projection p;
  const auto row = [&](const float* m, float* out) {
    for (int c = 0; c < 4; ++c)
      out[c] = (m[0] * camera[c] + m[1] * camera[4 + c] + m[2] * camera[8 + c] + (c == 3 ? m[3] : 0.f)) * (c == 3 ? 1.f : scale);
  };
  for (const float* m : {first, second})
    if (m[8] != 0.f || m[9] != 0.f || m[10] != 0.f || m[11] != 1.f) return p; // divided by q: not affine
  // Beyond a side of the first must mean beyond the same side of the second: second - 1/2 = k * (first - 1/2), k >= 1.
  float big = 0.f, k = 0.f;
  for (int i = 0; i < 8; ++i)
    if ((i & 3) != 3 && std::fabs(first[i]) > big) { big = std::fabs(first[i]); k = second[i] / first[i]; }
  if (!(big > 0.f) || !(k >= 1.f) || !(k < 1.1f)) return p;
  for (int i = 0; i < 8; ++i) {
    const float half = (i & 3) == 3 ? 0.5f : 0.f, want = k * (first[i] - half), got = second[i] - half;
    if (!(std::fabs(got - want) <= 1e-4f * (std::fabs(want) + ((i & 3) == 3 ? 1.f : big)))) return p;
  }
  row(first, p.s);
  row(first + 4, p.t);
  p.ok = true;
  for (int i = 0; i < 4; ++i) p.ok = p.ok && std::isfinite(p.s[i]) && std::isfinite(p.t[i]);
  return p;
}

inline uint32_t outside(const Projection& p, float x, float y, float z) { // a bit per side the point is beyond
  const float s = p.s[0] * x + p.s[1] * y + p.s[2] * z + p.s[3], t = p.t[0] * x + p.t[1] * y + p.t[2] * z + p.t[3];
  return (s < -kMargin ? 1u : 0u) | (s > 1.f + kMargin ? 2u : 0u) | (t < -kMargin ? 4u : 0u) | (t > 1.f + kMargin ? 8u : 0u);
}

struct Run { uint32_t first, count; }; // vertices; count 0: nothing to draw

// codes: one per vertex of a triangle strip. The run holds every triangle the picture can touch and starts at an even
// vertex, so each triangle keeps its winding.
inline Run touched(const uint8_t* codes, uint32_t count) {
  uint32_t lo = ~0u, hi = 0;
  for (uint32_t i = 0; i + 2u < count; ++i)
    if (!(codes[i] & codes[i + 1u] & codes[i + 2u])) {
      if (lo == ~0u) lo = i;
      hi = i;
    }
  if (lo == ~0u) return {0, 0};
  lo &= ~1u;
  return {lo, hi + 3u - lo};
}
} // namespace rlnx::shadowcut
