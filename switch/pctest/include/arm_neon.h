// RL-NX (Stage173): the NEON intrinsics this project uses, on GNU vector extensions, so the PC test program runs the same
// source paths as the console. Only what src/runtime and extern/aurora/lib call; test_neon_shim.cpp checks each against a
// scalar model. PC test program only: the Switch build uses the compiler's own <arm_neon.h>.
// RL_NX_PC_NEON (only the folder that records the profile, build_pc.sh PCFLAGS): the remaining NEON branches too, so that the
// recorded functions have the same control flow as the console's and their counts fit (clang drops the ones that differ).
#pragma once
#include <cmath>
#include <cstdint>
#include <cstring>
#include <type_traits>
#include <utility>
typedef uint8_t uint8x16_t __attribute__((vector_size(16)));   typedef uint8_t uint8x8_t __attribute__((vector_size(8)));
typedef int8_t int8x16_t __attribute__((vector_size(16)));     typedef int8_t int8x8_t __attribute__((vector_size(8)));
typedef uint16_t uint16x8_t __attribute__((vector_size(16)));  typedef uint16_t uint16x4_t __attribute__((vector_size(8)));
typedef int16_t int16x8_t __attribute__((vector_size(16)));    typedef int16_t int16x4_t __attribute__((vector_size(8)));
typedef uint32_t uint32x4_t __attribute__((vector_size(16)));  typedef uint32_t uint32x2_t __attribute__((vector_size(8)));
typedef int32_t int32x4_t __attribute__((vector_size(16)));    typedef int32_t int32x2_t __attribute__((vector_size(8)));
typedef uint64_t uint64x2_t __attribute__((vector_size(16)));  typedef uint64_t uint64x1_t __attribute__((vector_size(8)));
typedef int64_t int64x2_t __attribute__((vector_size(16)));
typedef float float32x4_t __attribute__((vector_size(16)));    typedef float float32x2_t __attribute__((vector_size(8)));
typedef double float64x2_t __attribute__((vector_size(16)));   typedef double float64x1_t __attribute__((vector_size(8)));
typedef float float32_t; typedef double float64_t;
#define RLN static inline __attribute__((always_inline))
template <class V, int N> struct rlnArr { V val[N]; };
using uint8x16x2_t = rlnArr<uint8x16_t, 2>; using uint8x16x3_t = rlnArr<uint8x16_t, 3>; using uint8x16x4_t = rlnArr<uint8x16_t, 4>;
using uint16x8x2_t = rlnArr<uint16x8_t, 2>; using uint16x8x3_t = rlnArr<uint16x8_t, 3>; using uint16x8x4_t = rlnArr<uint16x8_t, 4>;
using float32x4x2_t = rlnArr<float32x4_t, 2>; using float32x4x4_t = rlnArr<float32x4_t, 4>; using uint32x4x2_t = rlnArr<uint32x4_t, 2>;
namespace rln {
template <class V> using El = std::remove_cv_t<std::remove_reference_t<decltype(std::declval<V&>()[0])>>;
template <class V> constexpr int N = sizeof(V) / sizeof(El<V>);
template <class V> RLN V ld(const void* p) { V v; std::memcpy(&v, p, sizeof v); return v; }
template <class V> RLN void st(void* p, V v) { std::memcpy(p, &v, sizeof v); }
template <class V, class S> RLN V dup(S s) { V v; for (int i = 0; i < N<V>; i++) v[i] = El<V>(s); return v; }
template <class V, class F> RLN V map(F f) { V v; for (int i = 0; i < N<V>; i++) v[i] = f(i); return v; }
template <class V> RLN El<V> maxv(V v) { El<V> m = v[0]; for (int i = 1; i < N<V>; i++) if (v[i] > m) m = v[i]; return m; }
template <class H, class V> RLN H half(V v, int k) { H h; std::memcpy(&h, reinterpret_cast<const char*>(&v) + 8 * k, 8); return h; }
template <class V, class H> RLN V comb(H a, H b) { V v; std::memcpy(&v, &a, 8); std::memcpy(reinterpret_cast<char*>(&v) + 8, &b, 8); return v; }
template <int R, int S, class V> RLN V rev(V v) { V o; auto* s = reinterpret_cast<const uint8_t*>(&v); auto* d = reinterpret_cast<uint8_t*>(&o);
  for (unsigned i = 0; i < sizeof v; i += S) d[i] = s[(i / R) * R + (R - S - i % R)]; return o; }
template <class A, int K> RLN A ldn(const void* p) { A a; using V = std::remove_reference_t<decltype(a.val[0])>; auto* s = static_cast<const uint8_t*>(p);
  for (int i = 0; i < N<V>; i++) for (int k = 0; k < K; k++) { El<V> e; std::memcpy(&e, s + (i * K + k) * sizeof e, sizeof e); a.val[k][i] = e; } return a; }
template <int K, class A> RLN uint8x16_t tbl(A t, uint8x16_t ix) { uint8_t b[16 * K]; std::memcpy(b, &t, sizeof b);
  return map<uint8x16_t>([&](int i) { return uint8_t(ix[i] < 16 * K ? b[ix[i]] : 0); }); }
// AArch64 float to int: towards zero, saturating, NaN = 0
RLN int32_t cvts(float f) { return f != f ? 0 : f >= 2147483648.f ? INT32_MAX : f < -2147483648.f ? INT32_MIN : int32_t(f); }
}
#define RLN_LDST(sfx, V, H, T) RLN V vld1q_##sfx(const T* p) { return rln::ld<V>(p); } RLN H vld1_##sfx(const T* p) { return rln::ld<H>(p); } \
  RLN void vst1q_##sfx(T* p, V v) { rln::st(p, v); } RLN void vst1_##sfx(T* p, H v) { rln::st(p, v); } \
  RLN V vdupq_n_##sfx(T s) { return rln::dup<V>(s); } RLN H vdup_n_##sfx(T s) { return rln::dup<H>(s); } \
  RLN H vget_low_##sfx(V v) { return rln::half<H>(v, 0); } RLN H vget_high_##sfx(V v) { return rln::half<H>(v, 1); } \
  RLN V vcombine_##sfx(H a, H b) { return rln::comb<V>(a, b); } RLN T vgetq_lane_##sfx(V v, int i) { return v[i]; } RLN T vget_lane_##sfx(H v, int i) { return v[i]; } \
  RLN V vsetq_lane_##sfx(T s, V v, int i) { v[i] = s; return v; } RLN void vst1q_lane_##sfx(T* p, V v, int i) { T t = v[i]; std::memcpy(p, &t, sizeof t); }
RLN_LDST(u8, uint8x16_t, uint8x8_t, uint8_t) RLN_LDST(s8, int8x16_t, int8x8_t, int8_t) RLN_LDST(u16, uint16x8_t, uint16x4_t, uint16_t)
RLN_LDST(s16, int16x8_t, int16x4_t, int16_t) RLN_LDST(u32, uint32x4_t, uint32x2_t, uint32_t) RLN_LDST(s32, int32x4_t, int32x2_t, int32_t)
RLN_LDST(u64, uint64x2_t, uint64x1_t, uint64_t) RLN_LDST(f32, float32x4_t, float32x2_t, float) RLN_LDST(f64, float64x2_t, float64x1_t, double)
#define RLN_CASTS(to, V) RLN V vreinterpretq_##to##_u8(uint8x16_t v) { return (V)v; } RLN V vreinterpretq_##to##_s8(int8x16_t v) { return (V)v; } \
  RLN V vreinterpretq_##to##_u16(uint16x8_t v) { return (V)v; } RLN V vreinterpretq_##to##_s16(int16x8_t v) { return (V)v; } \
  RLN V vreinterpretq_##to##_u32(uint32x4_t v) { return (V)v; } RLN V vreinterpretq_##to##_s32(int32x4_t v) { return (V)v; } \
  RLN V vreinterpretq_##to##_u64(uint64x2_t v) { return (V)v; } RLN V vreinterpretq_##to##_f32(float32x4_t v) { return (V)v; } \
  RLN V vreinterpretq_##to##_f64(float64x2_t v) { return (V)v; }
RLN_CASTS(u8, uint8x16_t) RLN_CASTS(s8, int8x16_t) RLN_CASTS(u16, uint16x8_t) RLN_CASTS(s16, int16x8_t) RLN_CASTS(u32, uint32x4_t)
RLN_CASTS(s32, int32x4_t) RLN_CASTS(u64, uint64x2_t) RLN_CASTS(f32, float32x4_t) RLN_CASTS(f64, float64x2_t)
RLN int8x8_t vreinterpret_s8_u8(uint8x8_t v) { return (int8x8_t)v; } RLN uint32x2_t vreinterpret_u32_u8(uint8x8_t v) { return (uint32x2_t)v; }
RLN float32x2_t vreinterpret_f32_u32(uint32x2_t v) { return (float32x2_t)v; } RLN uint8x8_t vreinterpret_u8_u32(uint32x2_t v) { return (uint8x8_t)v; }
RLN float32x2_t vreinterpret_f32_u8(uint8x8_t v) { return (float32x2_t)v; } RLN uint8x8_t vreinterpret_u8_f32(float32x2_t v) { return (uint8x8_t)v; }
RLN uint8x16_t vrev32q_u8(uint8x16_t v) { return rln::rev<4, 1>(v); } RLN uint8x16_t vrev16q_u8(uint8x16_t v) { return rln::rev<2, 1>(v); }
RLN uint8x16_t vrev64q_u8(uint8x16_t v) { return rln::rev<8, 1>(v); } RLN uint8x8_t vrev32_u8(uint8x8_t v) { return rln::rev<4, 1>(v); }
RLN uint8x8_t vrev16_u8(uint8x8_t v) { return rln::rev<2, 1>(v); }
#define RLN_MAX(sfx, V, H, T) RLN V vmaxq_##sfx(V a, V b) { return rln::map<V>([&](int i) { return a[i] > b[i] ? a[i] : b[i]; }); } \
  RLN H vmax_##sfx(H a, H b) { return rln::map<H>([&](int i) { return a[i] > b[i] ? a[i] : b[i]; }); } \
  RLN T vmaxvq_##sfx(V v) { return rln::maxv(v); } RLN T vmaxv_##sfx(H v) { return rln::maxv(v); }
RLN_MAX(u8, uint8x16_t, uint8x8_t, uint8_t) RLN_MAX(u16, uint16x8_t, uint16x4_t, uint16_t) RLN_MAX(u32, uint32x4_t, uint32x2_t, uint32_t)
#define RLN_BIN(name, sfx, V, op) RLN V name##_##sfx(V a, V b) { return (V)(a op b); }
RLN_BIN(vaddq, f32, float32x4_t, +) RLN_BIN(vadd, f32, float32x2_t, +) RLN_BIN(vaddq, u16, uint16x8_t, +) RLN_BIN(vadd, u16, uint16x4_t, +)
RLN_BIN(vaddq, u32, uint32x4_t, +) RLN_BIN(vaddq, f64, float64x2_t, +) RLN_BIN(vsubq, f32, float32x4_t, -) RLN_BIN(vmulq, f32, float32x4_t, *)
RLN_BIN(vmul, f32, float32x2_t, *) RLN_BIN(vmulq, f64, float64x2_t, *) RLN_BIN(vorrq, u32, uint32x4_t, |) RLN_BIN(vandq, u32, uint32x4_t, &)
RLN_BIN(veorq, u32, uint32x4_t, ^) RLN_BIN(vorr, u8, uint8x8_t, |) RLN_BIN(vorrq, u8, uint8x16_t, |) RLN_BIN(vandq, u8, uint8x16_t, &)
RLN_BIN(veorq, u8, uint8x16_t, ^) RLN_BIN(vandq, u16, uint16x8_t, &) RLN_BIN(vorrq, u16, uint16x8_t, |) RLN_BIN(vaddq, s32, int32x4_t, +)
RLN uint32x4_t vceqq_u32(uint32x4_t a, uint32x4_t b) { return (uint32x4_t)(a == b); } RLN uint32x4_t vceqq_f32(float32x4_t a, float32x4_t b) { return (uint32x4_t)(a == b); }
RLN uint32x4_t vcltq_f32(float32x4_t a, float32x4_t b) { return (uint32x4_t)(a < b); } RLN uint8x8_t vcgt_s8(int8x8_t a, int8x8_t b) { return (uint8x8_t)(a > b); }
// RL-NX (Stage183): for the scattered objects' test (hle_yavin181.cpp)
RLN uint32x4_t vcgtq_f32(float32x4_t a, float32x4_t b) { return (uint32x4_t)(a > b); } RLN uint32x4_t vcgeq_f32(float32x4_t a, float32x4_t b) { return (uint32x4_t)(a >= b); }
RLN uint32x4_t vbicq_u32(uint32x4_t a, uint32x4_t b) { return a & ~b; } RLN uint32_t vaddvq_u32(uint32x4_t v) { return v[0] + v[1] + v[2] + v[3]; }
RLN uint32x4_t vtstq_u32(uint32x4_t a, uint32x4_t b) { return (uint32x4_t)((a & b) != 0u); }
RLN uint32x4_t vbslq_u32(uint32x4_t m, uint32x4_t a, uint32x4_t b) { return (m & a) | (~m & b); }
RLN float32x4_t vbslq_f32(uint32x4_t m, float32x4_t a, float32x4_t b) { return (float32x4_t)vbslq_u32(m, (uint32x4_t)a, (uint32x4_t)b); }
RLN float32x4_t vmulq_n_f32(float32x4_t a, float s) { return a * rln::dup<float32x4_t>(s); }
RLN float32x4_t vmulq_laneq_f32(float32x4_t a, float32x4_t b, int i) { return a * rln::dup<float32x4_t>(b[i]); }
RLN float32x4_t vfmaq_f32(float32x4_t a, float32x4_t b, float32x4_t c) { return rln::map<float32x4_t>([&](int i) { return std::fmaf(b[i], c[i], a[i]); }); }
RLN float64x2_t vfmaq_f64(float64x2_t a, float64x2_t b, float64x2_t c) { return rln::map<float64x2_t>([&](int i) { return std::fma(b[i], c[i], a[i]); }); }
RLN float32x4_t vfmaq_n_f32(float32x4_t a, float32x4_t b, float s) { return vfmaq_f32(a, b, rln::dup<float32x4_t>(s)); }
RLN float32x4_t vfmaq_laneq_f32(float32x4_t a, float32x4_t b, float32x4_t c, int i) { return vfmaq_n_f32(a, b, c[i]); }
RLN float32x4_t vabsq_f32(float32x4_t a) { return (float32x4_t)((uint32x4_t)a & 0x7FFFFFFFu); } RLN float32x4_t vnegq_f32(float32x4_t a) { return -a; }
RLN float64x2_t vnegq_f64(float64x2_t a) { return -a; }
RLN float vaddvq_f32(float32x4_t v) { return (v[0] + v[1]) + (v[2] + v[3]); }
RLN float32x4_t vcvtq_f32_s32(int32x4_t v) { return __builtin_convertvector(v, float32x4_t); } RLN float32x4_t vcvtq_f32_u32(uint32x4_t v) { return __builtin_convertvector(v, float32x4_t); }
RLN int32x4_t vcvtq_s32_f32(float32x4_t v) { return rln::map<int32x4_t>([&](int i) { return rln::cvts(v[i]); }); }
RLN float64x2_t vcvt_f64_f32(float32x2_t v) { return __builtin_convertvector(v, float64x2_t); } RLN float32x2_t vcvt_f32_f64(float64x2_t v) { return __builtin_convertvector(v, float32x2_t); }
RLN uint8x16_t vqaddq_u8(uint8x16_t a, uint8x16_t b) { uint8x16_t o; for (int i = 0; i < 16; i++) { const unsigned v = unsigned(a[i]) + b[i]; o[i] = uint8_t(v > 255 ? 255 : v); } return o; } // RL-NX (Stage175)
RLN uint8x16_t vqtbl1q_u8(uint8x16_t t, uint8x16_t i) { return rln::tbl<1>(t, i); } RLN uint8x16_t vqtbl2q_u8(uint8x16x2_t t, uint8x16_t i) { return rln::tbl<2>(t, i); }
RLN uint8x16_t vqtbl3q_u8(uint8x16x3_t t, uint8x16_t i) { return rln::tbl<3>(t, i); } RLN uint8x16_t vqtbl4q_u8(uint8x16x4_t t, uint8x16_t i) { return rln::tbl<4>(t, i); }
RLN float32x4_t vtrn1q_f32(float32x4_t a, float32x4_t b) { return {a[0], b[0], a[2], b[2]}; } RLN float32x4_t vtrn2q_f32(float32x4_t a, float32x4_t b) { return {a[1], b[1], a[3], b[3]}; }
RLN float32x4x2_t vtrnq_f32(float32x4_t a, float32x4_t b) { return {{vtrn1q_f32(a, b), vtrn2q_f32(a, b)}}; }
RLN float32x4x2_t vzipq_f32(float32x4_t a, float32x4_t b) { return {{{a[0], b[0], a[1], b[1]}, {a[2], b[2], a[3], b[3]}}}; }
RLN float32x4x2_t vuzpq_f32(float32x4_t a, float32x4_t b) { return {{{a[0], a[2], b[0], b[2]}, {a[1], a[3], b[1], b[3]}}}; }
RLN uint16x8_t vextq_u16(uint16x8_t a, uint16x8_t b, int n) { return rln::map<uint16x8_t>([&](int i) { return i + n < 8 ? a[i + n] : b[i + n - 8]; }); }
RLN uint8x8_t vshrn_n_u16(uint16x8_t a, int n) { return rln::map<uint8x8_t>([&](int i) { return uint8_t(a[i] >> n); }); }
RLN uint16x8_t vshlq_n_u16(uint16x8_t a, int n) { return a << (uint16_t)n; } RLN uint32x4_t vshrq_n_u32(uint32x4_t a, int n) { return a >> (uint32_t)n; }
RLN uint32x4_t vshlq_n_u32(uint32x4_t a, int n) { return a << (uint32_t)n; }
RLN uint16x8_t vshll_n_u8(uint8x8_t a, int n) { return rln::map<uint16x8_t>([&](int i) { return uint16_t(a[i] << n); }); }
RLN uint16x8_t vaddl_u8(uint8x8_t a, uint8x8_t b) { return rln::map<uint16x8_t>([&](int i) { return uint16_t(a[i] + b[i]); }); }
RLN uint8x16x2_t vld2q_u8(const uint8_t* p) { return rln::ldn<uint8x16x2_t, 2>(p); } RLN uint8x16x3_t vld3q_u8(const uint8_t* p) { return rln::ldn<uint8x16x3_t, 3>(p); }
RLN uint8x16x4_t vld4q_u8(const uint8_t* p) { return rln::ldn<uint8x16x4_t, 4>(p); } RLN uint16x8x2_t vld2q_u16(const uint16_t* p) { return rln::ldn<uint16x8x2_t, 2>(p); }
RLN uint16x8x3_t vld3q_u16(const uint16_t* p) { return rln::ldn<uint16x8x3_t, 3>(p); } RLN uint16x8x4_t vld4q_u16(const uint16_t* p) { return rln::ldn<uint16x8x4_t, 4>(p); }
RLN float32x4x4_t vld4q_f32(const float* p) { return rln::ldn<float32x4x4_t, 4>(p); }
// RL-NX (Stage181): collision tree. Maximum and minimum pass a NaN on, as FMAXV/FMINV do.
RLN float32x4_t vdivq_f32(float32x4_t a, float32x4_t b) { return a / b; } RLN uint32x4_t vcltzq_f32(float32x4_t a) { return (uint32x4_t)(a < 0.0f); }
RLN float vmaxvq_f32(float32x4_t a) { float m = a[0]; for (int i = 1; i < 4; ++i) m = m != m ? m : a[i] != a[i] || a[i] > m ? a[i] : m; return m; }
RLN float vminvq_f32(float32x4_t a) { float m = a[0]; for (int i = 1; i < 4; ++i) m = m != m ? m : a[i] != a[i] || a[i] < m ? a[i] : m; return m; }
