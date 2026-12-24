// RL-NX (Stage173): the shim's intrinsics that are easy to get wrong, against values from the Arm reference.
#include "include/arm_neon.h"
#include <cstdio>
static int bad = 0;
template <class V, class W> void eq(const char* n, V a, W b) { if (sizeof a != sizeof b || memcmp(&a, &b, sizeof a)) { bad++; printf("FAIL %s\n", n); } }
int main() {
    uint8_t b[64]; for (int i = 0; i < 64; i++) b[i] = uint8_t(i * 7 + 3);
    const auto v = vld1q_u8(b), w = vld1q_u8(b + 16);
    auto pick = [&](auto f) { uint8x16_t o; for (int i = 0; i < 16; i++) o[i] = b[f(i)]; return o; };
    eq("rev32", vrev32q_u8(v), pick([](int i) { return i ^ 3; }));
    eq("rev16", vrev16q_u8(v), pick([](int i) { return i ^ 1; }));
    eq("rev64", vrev64q_u8(v), pick([](int i) { return i ^ 7; }));
    const uint8x16_t ix = {0, 15, 16, 31, 32, 47, 48, 63, 64, 255, 1, 2, 3, 4, 5, 6};
    uint8x16x4_t t4{{v, w, vld1q_u8(b + 32), vld1q_u8(b + 48)}}; uint8x16_t r4;
    for (int i = 0; i < 16; i++) r4[i] = ix[i] < 64 ? b[ix[i]] : 0;
    eq("tbl4", vqtbl4q_u8(t4, ix), r4);
    uint8x16_t r1; for (int i = 0; i < 16; i++) r1[i] = ix[i] < 16 ? b[ix[i]] : 0;
    eq("tbl1", vqtbl1q_u8(v, ix), r1);
    const auto l4 = vld4q_u8(b); eq("ld4", l4.val[2], pick([](int i) { return i * 4 + 2; }));
    const auto l3 = vld3q_u8(b); eq("ld3", l3.val[1], pick([](int i) { return i * 3 + 1; }));
    const float32x4_t a = {1, 2, 3, 4}, c = {5, 6, 7, 8};
    eq("trn1", vtrn1q_f32(a, c), float32x4_t{1, 5, 3, 7}); eq("trn2", vtrn2q_f32(a, c), float32x4_t{2, 6, 4, 8});
    eq("zip0", vzipq_f32(a, c).val[0], float32x4_t{1, 5, 2, 6}); eq("uzp1", vuzpq_f32(a, c).val[1], float32x4_t{2, 4, 6, 8});
    eq("cvt", vcvtq_s32_f32(float32x4_t{3e9f, -3e9f, NAN, -1.9f}), int32x4_t{INT32_MAX, INT32_MIN, 0, -1});
    eq("comb", vcombine_f32(vget_high_f32(a), vget_low_f32(c)), float32x4_t{3, 4, 5, 6});
    const uint16x8_t h = {1, 2, 3, 4, 5, 6, 7, 8}, g = {9, 10, 11, 12, 13, 14, 15, 16};
    eq("ext", vextq_u16(h, g, 3), uint16x8_t{4, 5, 6, 7, 8, 9, 10, 11});
    eq("shrn", vshrn_n_u16(vdupq_n_u16(0x1234), 4), vdup_n_u8(0x23)); eq("shll", vshll_n_u8(vdup_n_u8(0xFF), 8), vdupq_n_u16(0xFF00));
    eq("bsl", vbslq_u32(vdupq_n_u32(0xFF00FF00), vdupq_n_u32(0x11223344), vdupq_n_u32(0x55667788)), vdupq_n_u32(0x11663388));
    eq("maxv", vmaxvq_u16(g), uint16_t(16)); eq("fma", vfmaq_n_f32(a, c, 2.f), float32x4_t{11, 14, 17, 20});
    eq("tst", vtstq_u32(uint32x4_t{1, 2, 4, 0}, vdupq_n_u32(5)), uint32x4_t{~0u, 0, ~0u, 0});
    // RL-NX (Stage183)
    eq("cgt", vcgtq_f32(float32x4_t{1, 2, NAN, 4}, float32x4_t{2, 2, 0, 3}), uint32x4_t{0, 0, 0, ~0u}); eq("cge", vcgeq_f32(float32x4_t{1, 2, NAN, 4}, float32x4_t{2, 2, 0, 3}), uint32x4_t{0, ~0u, 0, ~0u});
    eq("bic", vbicq_u32(vdupq_n_u32(0xFF00FF00), vdupq_n_u32(0x0F0F0F0F)), vdupq_n_u32(0xF000F000)); eq("addv", vaddvq_u32(uint32x4_t{1, 2, 4, 8}), uint32_t(15));
    eq("qadd", vqaddq_u8(vdupq_n_u8(250), ix), uint8x16_t{250, 255, 255, 255, 255, 255, 255, 255, 255, 255, 251, 252, 253, 254, 255, 255});
    printf(bad ? "FAILED %d\n" : "PASS neon shim\n", bad); return bad;
}
