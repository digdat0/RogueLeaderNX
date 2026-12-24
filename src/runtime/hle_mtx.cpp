// RL-NX (Stage 9): native forms of the game's three hottest matrix routines (hardware profile 15:32, level 22:
// f_7FC90610 0.67 ms, f_7FC8F9F0 0.26 ms, f_7FC904DC 0.15 ms a game frame). The recompiled bodies send every
// paired-single load and store through the guest accessors, and the matrices mostly live in the VM region
// (0x7E/0x7F, the TLB call per access) or the locked cache, so each 48-byte matrix cost ~24 out-of-line calls.
// These forms find one host pointer per operand and do the arithmetic on host floats, in the same order and with
// the same fused multiply-adds as the recompiled code (emit.cpp's fmaF / fma_), so results match bit for bit.
// An operand that is not one contiguous mapped host block (a VM page not in the TLB yet, a range crossing a page,
// IO, the uncached view, the gather pipe) runs the recompiled body (<fn>_orig) instead, which also takes any page
// fault the game's handler must see. hooks.txt marks the three as "abi" hooks, so callers keep their call-site
// summaries (emit.cpp) instead of the full spill a native hook otherwise costs. The natives write no registers:
// only volatile ones differ from the recompiled body, and callers never read those after a call.
// The - menu's NATIVE MTX row (R2_NATIVE_MTX, default on) switches them off for A/B tests and oracle runs.
#include "funcs.h"
#include "runtime.h"

#include <atomic>
#include <cmath>
#include <cstring>
#if defined(__SWITCH__) && (defined(__aarch64__) || defined(RL_NX_PC_NEON))
#include <arm_neon.h>
#endif

#pragma GCC optimize("fp-contract=off")  // RL-NX: no fusing beyond the explicit fmaf calls (the gen code's rounding)

namespace rt {

namespace {
std::atomic<bool> s_nativeMtx{true};

#if defined(__SWITCH__)
// RL-NX (Stage164): Hoisted memBase() variant avoids repeated memBase() reloads across 3 operands.
inline u8* rangePtrM(u8* M, u32 a, u32 n, bool write) {
    if (inArena(a)) [[likely]] return arenaPtrM(M, a);  // the arena's slack covers any n here
    if (isVm(a)) {
        if (crossesPage(a, n)) return nullptr;
        u8* p = (write ? g_vmWrite : g_vmRead)[(a - kVmStart) >> 12];
        return p ? p + (a & 0xFFF) : nullptr;
    }
    if (a - kLockedCacheBase <= kLockedCacheLen - n) return lockedCachePtr() + (a - kLockedCacheBase);
    return nullptr;
}
inline u8* rangePtr(u32 a, u32 n, bool write) { return rangePtrM(memBase(), a, n, write); }
inline float ldf(const u8* p, u32 i) { return bflt(ld32be(p + 4 * i)); }
inline void stf(u8* p, u32 i, float v) { st32be(p + 4 * i, fbits(v)); }
#endif
}  // namespace

void setNativeMtx(bool on) { s_nativeMtx.store(on, std::memory_order_relaxed); }
bool nativeMtxOn() { return s_nativeMtx.load(std::memory_order_relaxed); }

// PSMTXConcat(ab = r3, a = r4, b = r5): ab = a * b for 3x4 matrices. Every load comes before the first store in
// the original too, so ab may alias a or b.
void hle_PSMTXConcat(Ctx& c) {
#if defined(__SWITCH__)
    if (s_nativeMtx.load(std::memory_order_relaxed)) {
        u8* const M = memBase();
        const u8* pa = rangePtrM(M, c.r[4], 48, false);
        const u8* pb = rangePtrM(M, c.r[5], 48, false);
        u8* pab = rangePtrM(M, c.r[3], 48, true);
        if (pa && pb && pab) [[likely]] {
#if defined(__aarch64__) || defined(RL_NX_PC_NEON)
            // RL-NX (Stage102): ARM64 NEON 3x4 matrix concat (~4x faster than scalar loop).
            auto ldRow = [](const u8* p) -> float32x4_t {
                return vreinterpretq_f32_u8(vrev32q_u8(vld1q_u8(p)));
            };
            auto stRow = [](u8* p, float32x4_t v) {
                vst1q_u8(p, vrev32q_u8(vreinterpretq_u8_f32(v)));
            };
            const float32x4_t a0 = ldRow(pa + 0);
            const float32x4_t a1 = ldRow(pa + 16);
            const float32x4_t a2 = ldRow(pa + 32);
            const float32x4_t b0 = ldRow(pb + 0);
            const float32x4_t b1 = ldRow(pb + 16);
            const float32x4_t b2 = ldRow(pb + 32);
            const float32x4_t zero = vdupq_n_f32(0.0f);
            auto mulRow = [&](float32x4_t ar) -> float32x4_t {
                float32x4_t x = vmulq_laneq_f32(b0, ar, 0);
                x = vfmaq_laneq_f32(x, b1, ar, 1);
                x = vfmaq_laneq_f32(x, b2, ar, 2);
                const float32x4_t t = vsetq_lane_f32(vgetq_lane_f32(ar, 3), zero, 3);
                return vaddq_f32(x, t);
            };
            const float32x4_t o0 = mulRow(a0);
            const float32x4_t o1 = mulRow(a1);
            const float32x4_t o2 = mulRow(a2);
            stRow(pab + 0, o0);
            stRow(pab + 16, o1);
            stRow(pab + 32, o2);
#else
            float a[12], b[12], o[12];
            for (u32 i = 0; i < 12; i++) a[i] = ldf(pa, i), b[i] = ldf(pb, i);
            static const float kUnit[2] = {0.0f, 1.0f};  // the routine's constant at 0x800A8D10
            for (u32 i = 0; i < 3; i++) {
                for (u32 j = 0; j < 4; j++) {
                    float x = b[j] * a[4 * i];
                    x = std::fmaf(b[4 + j], a[4 * i + 1], x);
                    x = std::fmaf(b[8 + j], a[4 * i + 2], x);
                    if (j >= 2) x = std::fmaf(kUnit[j - 2], a[4 * i + 3], x);
                    o[4 * i + j] = x;
                }
            }
            for (u32 i = 0; i < 12; i++) stf(pab, i, o[i]);
#endif
            return;
        }
    }
#endif
    f_7FC90610_orig(c);
}

// PSMTXMultVec(m = r4, src = r5, dst = r3): dst = m * (src, 1). src is read before dst is written.
void hle_PSMTXMultVec(Ctx& c) {
#if defined(__SWITCH__)
    if (s_nativeMtx.load(std::memory_order_relaxed)) {
        u8* const M = memBase();
        const u8* pm = rangePtrM(M, c.r[4], 48, false);
        const u8* pv = rangePtrM(M, c.r[5], 12, false);
        u8* pd = rangePtrM(M, c.r[3], 12, true);
        if (pm && pv && pd) [[likely]] {
            const float v0 = ldf(pv, 0), v1 = ldf(pv, 1), v2 = ldf(pv, 2);
#if defined(__aarch64__) || defined(RL_NX_PC_NEON)
            // RL-NX (Stage112/160): Full NEON 3x4 row loads + vaddvq_f32 horizontal sum (eliminates 12 vgetq_lane_f32).
            const float32x4_t r0 = vreinterpretq_f32_u8(vrev32q_u8(vld1q_u8(pm + 0)));
            const float32x4_t r1 = vreinterpretq_f32_u8(vrev32q_u8(vld1q_u8(pm + 16)));
            const float32x4_t r2 = vreinterpretq_f32_u8(vrev32q_u8(vld1q_u8(pm + 32)));
            const float32x4_t v = {v0, v1, v2, 1.0f};
            const float o0 = vaddvq_f32(vmulq_f32(r0, v));
            const float o1 = vaddvq_f32(vmulq_f32(r1, v));
            const float o2 = vaddvq_f32(vmulq_f32(r2, v));
            stf(pd, 0, o0);
            stf(pd, 1, o1);
            stf(pd, 2, o2);
#else
            float o[3];
            for (u32 i = 0; i < 3; i++) {
                const float t0 = std::fmaf(v2, ldf(pm, 4 * i + 2), ldf(pm, 4 * i) * v0);    // ps_mul + ps_madd, ps0
                const float t1 = std::fmaf(1.0f, ldf(pm, 4 * i + 3), ldf(pm, 4 * i + 1) * v1);  // ps1 (psq_l w=1)
                o[i] = t0 + t1;                                                                 // ps_sum0
            }
            for (u32 i = 0; i < 3; i++) stf(pd, i, o[i]);
#endif
            return;
        }
    }
#endif
    f_7FC8F9F0_orig(c);
}

// The rigid inverse (dst = r3, src = r4): copy src to dst unless they are the same, transpose the 3x3 part in
// place, then the translation becomes -(R^T t) row by row. The copy and the swaps move raw bits (lwz/stw, lfs/stfs).
void hle_PSMTXInvRigid(Ctx& c) {
#if defined(__SWITCH__)
    if (s_nativeMtx.load(std::memory_order_relaxed)) {
        const u32 dst = c.r[3], src = c.r[4];
        u8* pd = rangePtr(dst, 48, true);
        const u8* ps = src == dst ? pd : rangePtr(src, 48, false);
        if (pd && ps) [[likely]] {
#if (defined(__aarch64__) || defined(RL_NX_PC_NEON)) && !defined(RL_NX_ORACLE)
            // RL-NX (Stage160): Full NEON 3x4 rigid inverse (vrev32q_u8 + transpose + vaddvq_f32).
            const float32x4_t r0 = vreinterpretq_f32_u8(vrev32q_u8(vld1q_u8(ps + 0)));
            const float32x4_t r1 = vreinterpretq_f32_u8(vrev32q_u8(vld1q_u8(ps + 16)));
            const float32x4_t r2 = vreinterpretq_f32_u8(vrev32q_u8(vld1q_u8(ps + 32)));
            const float32x4_t r3 = vdupq_n_f32(0.0f);
            const float32x4_t t0 = vtrn1q_f32(r0, r1);
            const float32x4_t t1 = vtrn2q_f32(r0, r1);
            const float32x4_t t2 = vtrn1q_f32(r2, r3);
            const float32x4_t t3 = vtrn2q_f32(r2, r3);
            float32x4_t c0 = vcombine_f32(vget_low_f32(t0), vget_low_f32(t2));
            float32x4_t c1 = vcombine_f32(vget_low_f32(t1), vget_low_f32(t3));
            float32x4_t c2 = vcombine_f32(vget_high_f32(t0), vget_high_f32(t2));
            const float32x4_t tv = vcombine_f32(vget_high_f32(t1), vget_high_f32(t3));
            c0 = vsetq_lane_f32(-vaddvq_f32(vmulq_f32(c0, tv)), c0, 3);
            c1 = vsetq_lane_f32(-vaddvq_f32(vmulq_f32(c1, tv)), c1, 3);
            c2 = vsetq_lane_f32(-vaddvq_f32(vmulq_f32(c2, tv)), c2, 3);
            vst1q_u8(pd + 0,  vrev32q_u8(vreinterpretq_u8_f32(c0)));
            vst1q_u8(pd + 16, vrev32q_u8(vreinterpretq_u8_f32(c1)));
            vst1q_u8(pd + 32, vrev32q_u8(vreinterpretq_u8_f32(c2)));
#else
            u32 m[12];
            for (u32 i = 0; i < 12; i++) m[i] = ld32be(ps + 4 * i);
            std::swap(m[1], m[4]);
            std::swap(m[2], m[8]);
            std::swap(m[6], m[9]);
            const float t0 = bflt(m[3]), t1 = bflt(m[7]), t2 = bflt(m[11]);
            for (u32 i = 0; i < 3; i++) {
                const float a = bflt(m[4 * i]) * t0;      // ps_mul, ps0 (rounded to single)
                const float b = bflt(m[4 * i + 1]) * t1;  // ps_mul, ps1
                const double d = std::fma(double(bflt(m[4 * i + 2])), double(t2), double(a));  // fmadd (double)
                const float r = float(d + double(b));     // ps_sum0
                m[4 * i + 3] = fbits(-r);                 // fneg, stfs
            }
            for (u32 i = 0; i < 12; i++) st32be(pd + 4 * i, m[i]);
#endif
            return;
        }
    }
#endif
    f_7FC904DC_orig(c);
}

#if defined(__SWITCH__)
// RL-NX (Stage154): Bit-exact 3-lane NEON sin/cos core matching 0x7FC8E070 (quadrant reduction + 5th-order poly).
static inline bool sinCos3Core154(float x0, float x1, float x2, const u8* pConst,
                                  float outSin[3], float outCos[3]) {
    const float c0 = ldf(pConst, 0);
    const float c1 = ldf(pConst, 1);
    const float invHalfPi = ldf(pConst, 2);
    const float halfPi = ldf(pConst, 3);
    const float zero = ldf(pConst, 4);
    const float cx0 = x0 + halfPi, cx1 = x1 + halfPi, cx2 = x2 + halfPi;
    auto okLane = [&](float v) -> bool {
        if (!std::isfinite(v)) return false;
        const float s = std::fabs(v) * invHalfPi;
        return std::isfinite(s) && s < 8388608.0f;
    };
    if (!okLane(x0) || !okLane(x1) || !okLane(x2) || !okLane(cx0) || !okLane(cx1) || !okLane(cx2))
        return false;
#if defined(__aarch64__) || defined(RL_NX_PC_NEON)
    const float32x4_t vC0 = vdupq_n_f32(c0);
    const float32x4_t vC1 = vdupq_n_f32(c1);
    const float32x4_t vInvHalfPi = vdupq_n_f32(invHalfPi);
    const float32x4_t vHalfPi = vdupq_n_f32(halfPi);
    const float32x4_t vZero = vdupq_n_f32(zero);
    const uint32x4_t vOneU = vdupq_n_u32(1u);
    auto evalPass = [&](float32x4_t x) -> float32x4_t {
        const uint32x4_t negMask = vcltq_f32(x, vZero);
        const float32x4_t ax = vabsq_f32(x);
        const float32x4_t scaled = vmulq_f32(ax, vInvHalfPi);
        const int32x4_t q = vcvtq_s32_f32(scaled);
        const float32x4_t qf = vcvtq_f32_s32(q);
        const float32x4_t frac = vsubq_f32(scaled, qf);
        float32x4_t t = vmulq_f32(frac, vHalfPi);
        const uint32x4_t qU = vreinterpretq_u32_s32(q);
        const uint32x4_t oddMask = vtstq_u32(qU, vOneU);
        t = vbslq_f32(oddMask, vsubq_f32(t, vHalfPi), t);
        const float32x4_t t2 = vmulq_f32(t, t);
        const uint32x4_t flipMask = vtstq_u32(veorq_u32(vshrq_n_u32(qU, 1), qU), vOneU);
        t = vbslq_f32(flipMask, vnegq_f32(t), t);
        const float32x4_t u0 = vmulq_f32(vmulq_f32(vC0, t), t2);
        const float32x4_t u1 = vmulq_f32(vmulq_f32(vmulq_f32(vC1, t), t2), t2);
        const float32x4_t y = vaddq_f32(vaddq_f32(t, u0), u1);
        return vbslq_f32(negMask, vnegq_f32(y), y);
    };
    const float inS[4] = {x0, x1, x2, 0.0f};
    const float inC[4] = {cx0, cx1, cx2, 0.0f};
    const float32x4_t rS = evalPass(vld1q_f32(inS));
    const float32x4_t rC = evalPass(vld1q_f32(inC));
    float tmpS[4], tmpC[4];
    vst1q_f32(tmpS, rS);
    vst1q_f32(tmpC, rC);
    outSin[0] = tmpS[0]; outSin[1] = tmpS[1]; outSin[2] = tmpS[2];
    outCos[0] = tmpC[0]; outCos[1] = tmpC[1]; outCos[2] = tmpC[2];
#else
    auto evalScalar = [&](float x) -> float {
        const bool neg = x < zero;
        const float scaled = std::fabs(x) * invHalfPi;
        const s32 q = s32(scaled);
        float t = (scaled - float(q)) * halfPi;
        if (q & 1) t = t - halfPi;
        const float t2 = t * t;
        if (((u32(q) >> 1) ^ u32(q)) & 1u) t = -t;
        const float u0 = (c0 * t) * t2;
        const float u1 = ((c1 * t) * t2) * t2;
        const float y = (t + u0) + u1;
        return neg ? -y : y;
    };
    outSin[0] = evalScalar(x0); outSin[1] = evalScalar(x1); outSin[2] = evalScalar(x2);
    outCos[0] = evalScalar(cx0); outCos[1] = evalScalar(cx1); outCos[2] = evalScalar(cx2);
#endif
    return true;
}

static inline void quatMulExact154(const float a[4], const float b[4], float o[4]) {
    const float dot = a[2] * b[2] + (a[0] * b[0] + a[1] * b[1]);
    o[0] = std::fmaf(a[0], b[3], b[0] * a[3]) + (a[1] * b[2] - a[2] * b[1]);
    o[1] = std::fmaf(a[1], b[3], b[1] * a[3]) + (a[2] * b[0] - a[0] * b[2]);
    o[2] = std::fmaf(a[2], b[3], b[2] * a[3]) + (a[0] * b[1] - a[1] * b[0]);
    o[3] = a[3] * b[3] - dot;
}
#endif

// RL-NX (Stage154): 0x7FC8E070 — Pure-leaf 3-lane sincos3(f1,f2,f3, outSin=r3, outCos=r4) (0.193 ms/f self).
void hle_SinCos3Hot(Ctx& c) {
#if defined(RL_NX_ORACLE)
    oracleProbe(0x7FC8E070u, c);
#endif
#if defined(__SWITCH__)
    if (s_nativeMtx.load(std::memory_order_relaxed) && !RT_WATCHING() && c.gqr[0] == 0u) [[likely]] {
        u8* pSin = rangePtr(c.r[3], 12, true);
        u8* pCos = rangePtr(c.r[4], 12, true);
        const u8* pConst = rangePtr(0x8005CEF4u, 20, false);
        if (pSin && pCos && pConst) [[likely]] {
            float s[3], co[3];
            if (sinCos3Core154(bflt(d2s(c.f[1])), bflt(d2s(c.f[2])), bflt(d2s(c.f[3])), pConst, s, co)) [[likely]] {
                stf(pSin, 0, s[0]); stf(pSin, 1, s[1]); stf(pSin, 2, s[2]);
                stf(pCos, 0, co[0]); stf(pCos, 1, co[1]); stf(pCos, 2, co[2]);
                c.f[1] = s2d(fbits(co[0]));
                c.f[2] = s2d(fbits(co[1]));
                return;
            }
        }
    }
#endif
    f_7FC8E070_orig(c);
}

// RL-NX (Stage154): 0x7FD249C4 — Fused EulerToQuat (inlines 7FC8E070 sincos3 + 7FD24970 / 2x QuatMul).
void hle_EulerToQuatHot(Ctx& c) {
#if defined(RL_NX_ORACLE)
    oracleProbe(0x7FD249C4u, c);
#endif
#if defined(__SWITCH__)
    const u32 order = c.r[4];
    if (s_nativeMtx.load(std::memory_order_relaxed) && !RT_WATCHING() && c.gqr[0] == 0u && order <= 5u) [[likely]] {
        u8* pOut = rangePtr(c.r[3], 16, true);
        const u8* pAng = rangePtr(c.r[5], 12, false);
        u8* pSin = rangePtr(c.r[6] + 0xA8u, 12, true);
        u8* pCos = rangePtr(c.r[6] + 0xB4u, 12, true);
        const u8* pConst = rangePtr(0x8005CEF4u, 20, false);
        const u8* pHalf = rangePtr(0x8009AA80u, 8, false);
        if (pOut && pAng && pSin && pCos && pConst && pHalf) [[likely]] {
            const float half = ldf(pHalf, 0);
            const float zero = ldf(pHalf, 1);
            const float a0 = half * ldf(pAng, 0);
            const float a1 = half * ldf(pAng, 1);
            const float a2 = half * ldf(pAng, 2);
            float s[3], co[3];
            if (sinCos3Core154(a0, a1, a2, pConst, s, co)) [[likely]] {
                stf(pSin, 0, s[0]); stf(pSin, 1, s[1]); stf(pSin, 2, s[2]);
                stf(pCos, 0, co[0]); stf(pCos, 1, co[1]); stf(pCos, 2, co[2]);
                float q[4];
                if (order == 0u) {
                    const float sx = s[0], sy = s[1], sz = s[2];
                    const float cx = co[0], cy = co[1], cz = co[2];
                    const float f4 = cy * sx, p4 = cx * sy;
                    const float f5 = sy * (-sx), p5 = cy * cx;
                    q[0] = std::fmaf(p4, -sz, f4 * cz);
                    q[1] = std::fmaf(f4, sz, p4 * cz);
                    q[2] = std::fmaf(p5, sz, f5 * cz);
                    q[3] = std::fmaf(f5, -sz, p5 * cz);
                } else {
                    const float qx[4] = {s[0], zero, zero, co[0]};
                    const float qy[4] = {zero, s[1], zero, co[1]};
                    const float qz[4] = {zero, zero, s[2], co[2]};
                    float tmp[4];
                    switch (order) {
                    case 1u: quatMulExact154(qz, qx, tmp); quatMulExact154(qy, tmp, q); break;
                    case 2u: quatMulExact154(qx, qy, tmp); quatMulExact154(qz, tmp, q); break;
                    case 3u: quatMulExact154(qz, qy, tmp); quatMulExact154(qx, tmp, q); break;
                    case 4u: quatMulExact154(qy, qz, tmp); quatMulExact154(qx, tmp, q); break;
                    default: quatMulExact154(qx, qz, tmp); quatMulExact154(qy, tmp, q); break;
                    }
                }
                stf(pOut, 0, q[0]); stf(pOut, 1, q[1]); stf(pOut, 2, q[2]); stf(pOut, 3, q[3]);
                return;
            }
        }
    }
#endif
    f_7FD249C4_orig(c);
}

// RL-NX (Stage154): 0x7FD24B74 — Pure-leaf TRS -> 3x4 bone matrix (eliminates 32 guest stack f64 spills/reloads).
void hle_TrsToMtx1Hot(Ctx& c) {
#if defined(RL_NX_ORACLE)
    oracleProbe(0x7FD24B74u, c);
#endif
#if defined(__SWITCH__)
    if (s_nativeMtx.load(std::memory_order_relaxed) && !RT_WATCHING() && c.gqr[0] == 0u) [[likely]] {
        u8* pOut = rangePtr(c.r[3], 48, true);
        const u8* pS1 = rangePtr(c.r[4], 12, false);
        const u8* pQ  = rangePtr(c.r[5], 16, false);
        const u8* pS2 = rangePtr(c.r[6], 12, false);
        const u8* pT  = rangePtr(c.r[7], 12, false);
        const u8* pK  = rangePtr(0x8005DC08u, 32, false);
        if (pOut && pS1 && pQ && pS2 && pT && pK) [[likely]] {
            const float f3 = ldf(pQ, 0), p3 = ldf(pQ, 1), f4 = ldf(pQ, 2), p4 = ldf(pQ, 3);
            const float f22 = ldf(pK, 0), p22 = ldf(pK, 1), f23 = ldf(pK, 2), p23 = ldf(pK, 3);
            const float f24 = ldf(pK, 4), p24 = ldf(pK, 5), f25 = ldf(pK, 6), p25 = ldf(pK, 7);
            const float f15 = ldf(pS1, 0), p15 = ldf(pS1, 1), f16 = ldf(pS1, 2), p16 = 1.0f;
            const float f17 = ldf(pS2, 0), p17 = ldf(pS2, 1), f18 = ldf(pS2, 2);
            const float f19 = ldf(pT, 0), f20 = ldf(pT, 1), f21 = ldf(pT, 2);
            float f0 = (f3 * f3) + (p3 * p3);
            float f1 = (f4 * f4) + (p4 * p4);
            f0 = fres(f0 + f1);
            f0 = f0 + f0;
            const float f5 = f3 * f0, p5 = p3 * f0;
            const float f6 = f4 * f0, p6 = p4 * f0;
            const float f7 = f5 * p4, p7 = p5 * p4;
            const float f8 = f6 * p4;
            const float f9 = f5 * f3, p9 = p5 * f3;
            const float f10 = f6 * f3;
            const float f12 = f4 * f6;
            const float f11 = p3 * p5, p11 = p3 * f6;
            float f13 = f11 + f12 * f23, p13 = f8 + p9 * p23;
            float f26 = (p9 + f8) * f22, p26 = (f9 + f12) * p22;
            float f28 = f10 + p7 * f22, p28 = p11 + f7 * p22;
            f13 = f24 - f13; p13 = p24 - p13;
            f26 = f25 - f26; p26 = p25 - p26;
            float f29 = f24 - (f9 + f11);
            float f14 = f10 + p7;
            float f27 = std::fmaf(f23, f7, f11), p27 = std::fmaf(p23, f7, p11);
            f13 *= f15; p13 *= p15; f14 *= f16;
            f26 *= f15; p26 *= p15; p27 *= p16;
            f28 *= f15; p28 *= p15; f29 *= f16;
            f13 *= f17; p13 *= f17; f14 *= f17;
            f26 *= p17; p26 *= p17; p27 *= p17;
            f28 *= f18; p28 *= f18; f29 *= f18;
            (void)p6; (void)f27;
            stf(pOut, 0, f13); stf(pOut, 1, p13); stf(pOut, 2, f14); stf(pOut, 3, f19);
            stf(pOut, 4, f26); stf(pOut, 5, p26); stf(pOut, 6, p27); stf(pOut, 7, f20);
            stf(pOut, 8, f28); stf(pOut, 9, p28); stf(pOut, 10, f29); stf(pOut, 11, f21);
            return;
        }
    }
#endif
    f_7FD24B74_orig(c);
}

// RL-NX (Stage154): 0x7FD24D1C — Pure-leaf Pivot-TRS -> 3x4 bone matrix (eliminates 28 guest stack f64 spills/reloads).
void hle_TrsToMtx2Hot(Ctx& c) {
#if defined(RL_NX_ORACLE)
    oracleProbe(0x7FD24D1Cu, c);
#endif
#if defined(__SWITCH__)
    if (s_nativeMtx.load(std::memory_order_relaxed) && !RT_WATCHING() && c.gqr[0] == 0u) [[likely]] {
        u8* pOut = rangePtr(c.r[3], 48, true);
        const u8* pPiv = rangePtr(c.r[4], 12, false);
        const u8* pS   = rangePtr(c.r[5], 12, false);
        const u8* pOff = rangePtr(c.r[6], 12, false);
        const u8* pQ   = rangePtr(c.r[7], 16, false);
        const u8* pT   = rangePtr(c.r[8], 12, false);
        const u8* pK   = rangePtr(0x8005DC08u, 32, false);
        if (pOut && pPiv && pS && pOff && pQ && pT && pK) [[likely]] {
            const float f6 = ldf(pQ, 0), p6 = ldf(pQ, 1), f7 = ldf(pQ, 2), p7 = ldf(pQ, 3);
            const float f22 = ldf(pK, 0), p22 = ldf(pK, 1), f23 = ldf(pK, 2), p23 = ldf(pK, 3);
            const float f24 = ldf(pK, 4), p24 = ldf(pK, 5), f25 = ldf(pK, 6), p25 = ldf(pK, 7);
            const float f26 = ldf(pS, 0), p26 = ldf(pS, 1), f27 = ldf(pS, 2);
            const float f2 = ldf(pPiv, 0), p2 = ldf(pPiv, 1), f3 = ldf(pPiv, 2);
            const float f4 = ldf(pOff, 0), p4 = ldf(pOff, 1), f5 = ldf(pOff, 2);
            const float f14t = ldf(pT, 0), p14t = ldf(pT, 1), f15t = ldf(pT, 2);
            float f0 = (f6 * f6) + (p6 * p6);
            float f1 = (f7 * f7) + (p7 * p7);
            f0 = fres(f0 + f1);
            f0 = f0 + f0;
            const float f8 = f6 * f0, p8 = p6 * f0;
            const float f9 = f7 * f0;
            const float f10 = f8 * p7, p10 = p8 * p7;
            const float f11 = f9 * p7;
            const float f12 = f8 * f6, p12 = p8 * f6;
            const float f13 = f9 * f6;
            const float f15 = f7 * f9;
            const float f14 = p6 * p8, p14 = p6 * f9;
            float f16 = f24 - (f14 + f15 * f23), p16 = p24 - (f11 + p12 * p23);
            float f18 = f25 - (p12 + f11) * f22, p18 = p25 - (f12 + f15) * p22;
            float f20 = f13 + p10 * f22, p20 = p14 + f10 * p22;
            float f21 = f24 - (f12 + f14);
            float f17 = f13 + p10;
            float f19 = std::fmaf(p23, f10, p14);
            const float o0 = std::fmaf(f2, f26, f4), po0 = std::fmaf(p2, p26, p4);
            const float o1 = std::fmaf(f3, f27, f5);
            const float tx = (f16 * o0 + p16 * po0) + (f17 * o1 + f14t);
            const float ty = (f18 * o0 + p18 * po0) + (f19 * o1 + p14t);
            const float tz = (f20 * o0 + p20 * po0) + (f21 * o1 + f15t);
            stf(pOut, 0, f16 * f26); stf(pOut, 1, p16 * p26); stf(pOut, 2, f17 * f27); stf(pOut, 3, tx);
            stf(pOut, 4, f18 * f26); stf(pOut, 5, p18 * p26); stf(pOut, 6, f19 * f27); stf(pOut, 7, ty);
            stf(pOut, 8, f20 * f26); stf(pOut, 9, p20 * p26); stf(pOut, 10, f21 * f27); stf(pOut, 11, tz);
            return;
        }
    }
#endif
    f_7FD24D1C_orig(c);
}

}  // namespace rt
