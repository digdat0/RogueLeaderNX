// RL-NX (Stage150): native HeightTerrainWalk (7FCBE5F0), the serpentine walk over the heightmap that fills the
// per-band span records. The recompiled body spent 0.215 ms/frame on the game thread (4866 profile, heavy Hoth),
// most of it in stack-local traffic, CR packing for the fcmp/cror chains and the out-of-line GQR7 heightmap load.
// This native keeps the walk's locals in host registers, evaluates the compares directly and dequantizes inline.
// It mirrors the generated code (r2recomp float typing: the same float/double operations, roundings and fma), calls
// the three recompiled callees (7FCBDBB0, 7FCBDE4C, HeightTerrainNextRow 7FCBE108) exactly as the original does,
// flushes the locals those callees read through pointers before each call and reloads them after, and leaves Ctx
// as the original's epilogue does (callee-saved FPR/GPR values restored, ps1 of f27-f30 = the loaded constants,
// c.ca from the addic/subfe pair, r3/r4 from the last call). Guards run before the first side effect; anything
// unusual takes the original. Interrupts are taken after it returns (as for every hot native), not mid-walk.
#include "funcs.h"
#include "runtime.h"
#include <atomic>

namespace rt {
bool hotMasterOn(); bool hotFunctionDisabled(u32);
namespace {
constexpr u32 kG = 0x7FDF5E60u;  // the heightmap terrain state (symbols.txt HeightTerrainWalk / NextRow)
bool s_walkDisabled = false;
std::atomic<u64> s_walkCalls{0}, s_walkFallbacks{0};
// RL-NX (Stage150): single writer (the game thread), relaxed load+store instead of an atomic add.
inline void bump(std::atomic<u64>& v) { v.store(v.load(std::memory_order_relaxed) + 1, std::memory_order_relaxed); }

// psq_l f2,0(r3),0,7: two values through GQR7. RL-NX (Stage159): inline u16/s16/u8/s8 so Hoth avoids psqLoadQF.
struct Pair { float a, b; };
inline Pair heightPair(Ctx& c, u8* M, u32 p, u32 gqr, float scale) {
    const u32 type = (gqr >> 16) & 7u;
    if (type == 7u)
        return {float(s16(rd16V(M, p))) * scale, float(s16(rd16V(M, p + 2))) * scale};
    if (type == 5u)
        return {float(u16(rd16V(M, p))) * scale, float(u16(rd16V(M, p + 2))) * scale};
    if (type == 4u)
        return {float(u8(rd8V(M, p))) * scale, float(u8(rd8V(M, p + 1))) * scale};
    if (type == 6u)
        return {float(s8(rd8V(M, p))) * scale, float(s8(rd8V(M, p + 1))) * scale};
    const auto q = psqLdFV(c, M, p, false, gqr);
    return {q.a, q.b};
}

// The distance setup shared by the walk's start and every new row (7FCBE6A8-7FCBE79C / 7FCBEC58-7FCBED2C):
// d = |(col*128+64, K1, row*128+64) - eye|^2, step = K3 + K2 * (+-dx), band k from the threshold table.
struct Band { double d, step, thr; u32 k; };
inline Band bandSetup(u8* M, u32 col, u32 row, double magic, float k1, double k2, double k3) {
    const float v0 = float(bdbl((u64(0x43300000u) << 32) | ((((col << 7) + 64u)) ^ 0x80000000u)) - magic);
    const float v2 = float(bdbl((u64(0x43300000u) << 32) | ((((row << 7) + 64u)) ^ 0x80000000u)) - magic);
    const float a0 = v0 - bflt(rd32V(M, kG + 0x328)), a1 = k1 - bflt(rd32V(M, kG + 0x32C));
    const float a2 = v2 - bflt(rd32V(M, kG + 0x330));
    const float sq0 = a0 * a0, sq1 = a1 * a1;
    const double f5 = rsingle(fma_(a2, a2, sq0));
    Band b;
    b.d = rsingle(f5 + double(sq1));
    double t = double(a0);
    if (!(s32(rd32V(M, kG + 0x25C)) > 0)) t = fneg_(t);
    b.step = rsingle(k3 + rsingle(k2 * t));
    u32 k = rd32V(M, kG + 0x18) + 1u;
    while (b.d < s2d(rd32V(M, kG + 0x38 + k * 4u))) --k;
    b.k = k;
    b.thr = s2d(rd32V(M, kG + 0x3C + k * 4u));
    return b;
}

inline void fromCtx(const Ctx& c, float (&f)[9], float (&p)[9]) {  // f14..f22 and their ps1 halves after a callee
    for (int i = 0; i < 9; ++i) { f[i] = bflt(d2s(c.f[14 + i])); p[i] = bflt(d2s(c.ps1[14 + i])); }
}

bool walkNative(Ctx& c) {
    if (g_trace || RT_WATCHING() || (g_irqPending && !g_oracleIo)) return false;
    const u32 sp0 = c.r[1];
    if (sp0 < 0x80001000u || sp0 > 0x817FFFF0u) return false;  // the stack forms below assume MEM1 (as gen does)
    u8* const M = memBase();
    const u32 S = c.r[3], r2 = c.r[2];
    const u32 lr0 = c.lr;
    double fsave[18];
    for (int i = 0; i < 18; ++i) fsave[i] = c.f[14 + i];
    u32 rsave[10];
    for (int i = 0; i < 10; ++i) rsave[i] = c.r[22 + i];

    // prologue: LR into the caller's frame, back chain, r1
    wr32S(M, sp0 + 4, lr0);
    const u32 sp = sp0 - 296u;
    wr32S(M, sp, sp0);
    c.r[1] = sp;
    // r28 = (lhz 1150(S) != 0) through addic/subfe, with the same carry
    const u32 h = rd16V(M, S + 1150u);
    const u32 n5 = 0u - h;
    const u32 t4 = addCarry(c, n5, 0xFFFFFFFFu);
    const u32 flag = addeCarry(c, ~t4, n5) & 0xFFu;
    const u32 r3a = rd32V(M, S + 1156u);
    c.lr = 0x7FCBE674u;
    c.r[3] = r3a;
    (void)f_7FCBDBB0_reg(c, r3a);
    const float f23 = bflt(d2s(c.f[23])), f24 = bflt(d2s(c.f[24])), f25 = bflt(d2s(c.f[25])), p25 = bflt(d2s(c.ps1[25]));
    wr32S(M, sp + 8, sp + 52);
    wr32S(M, sp + 12, sp + 60);
    c.lr = 0x7FCBE6A8u;
    c.r[1] = sp; c.r[3] = S; c.r[4] = sp + 64; c.r[5] = sp + 88; c.r[6] = sp + 84; c.r[7] = sp + 80; c.r[8] = sp + 76;
    c.r[9] = sp + 61; c.r[10] = sp + 56;
    (void)f_7FCBDE4C_reg(c, S, sp + 64, sp + 88, sp + 84, sp + 80, sp + 76);
    float f[9], p[9];  // f14..f22
    fromCtx(c, f, p);

    const double magic = bdbl(rd64S(M, r2 - 22672u));
    const float k1 = bflt(rd32S(M, r2 - 22692u));
    const float k2 = bflt(rd32S(M, r2 - 22656u)), k3 = bflt(rd32S(M, r2 - 22660u)), k4 = bflt(rd32S(M, r2 - 22652u));

    // the walk's locals (guest stack slots 52, 56, 60, 61, 64, 84, 88)
    u32 col = rd32S(M, sp + 88), row = rd32S(M, sp + 84), P = rd32S(M, sp + 64);
    u32 L52 = rd32S(M, sp + 52), L56 = rd32S(M, sp + 56);
    u32 b60 = rd8S(M, sp + 60), b61 = rd8S(M, sp + 61);
    Band bd = bandSetup(M, col, row, magic, k1, k2, k3);
    double d = bd.d, step = bd.step, thr = bd.thr;
    u32 k = bd.k;
    u32 r22 = rsave[0], r24 = rsave[2];
    u32 gqr = c.gqr[7];
    float scale = g_psqLoadScale[(gqr >> 24) & 0x3F];
    u32 r3 = 0;
    float f1a = 0.0f, f1b = 0.0f;  // RL-NX (Stage151): the guest's f1 pair after the latest iteration
    for (;;) {
        // 7FCBE7D0
        const Pair hp = heightPair(c, M, P, gqr, scale);
        const float m = f25 * p[8];  // ps_muls1 f1,f25,f22 (ps0)
        (void)p25;
        const bool cond5 = (hp.a < hp.b || hp.a == hp.b) && hp.a < m && f[8] < hp.b;
        if (k != r22) {
            if (b61) {
                const u32 n = u32(s32(s16(rd16V(M, r24 + 2))));
                wr16V(M, r24 + (n << 2) + 10, col);
                wr16V(M, r24 + 2, u32(s32(s16(rd16V(M, r24 + 2)))) + 1u);
                b61 = 0;
            }
            if (b60) {
                const u32 n = u32(s32(s16(rd16V(M, r24 + 6))));
                wr16V(M, r24 + (n << 2) + 42, col);
                wr16V(M, r24 + 6, u32(s32(s16(rd16V(M, r24 + 6)))) + 1u);
                b60 = 0;
            }
            r22 = k;
        }
        // 7FCBE87C
        if (cond5 && s32(k) < 4) {
            if (!b61) {
                r24 = rd32V(M, kG + 0x358 + (k << 2));
                if (s32(s16(rd16V(M, r24 + 2))) == 8) {
                    wr16V(M, r24 + 34, u32(s32(s16(rd16V(M, r24 + 38)))));
                    wr16V(M, r24 + 2, u32(s32(s16(rd16V(M, r24 + 2)))) - 1u);
                }
                const u32 n = u32(s32(s16(rd16V(M, r24 + 2))));
                wr16V(M, r24 + (n << 2) + 8, col);
                b61 = 1;
            }
        } else if (b61) {
            const u32 n = u32(s32(s16(rd16V(M, r24 + 2))));
            wr16V(M, r24 + (n << 2) + 10, col);
            wr16V(M, r24 + 2, u32(s32(s16(rd16V(M, r24 + 2)))) + 1u);
            b61 = 0;
        }
        // 7FCBE924
        if (flag) {
            if (f[8] < f24 && f23 < m && s32(k) < 4 && col != L52) {
                if (!b60) {
                    bool in;
                    if (s32(rd32V(M, kG + 0x25C)) > 0) in = !(s32(col) < s32(L56)) && s32(col) < s32(L52);
                    else in = !(s32(col) > s32(L56)) && s32(col) > s32(L52);
                    if (in) {
                        r24 = rd32V(M, kG + 0x358 + (k << 2));
                        const u32 n = u32(s32(s16(rd16V(M, r24 + 6))));
                        wr16V(M, r24 + (n << 2) + 40, col);
                        b60 = 1;
                    }
                }
            } else if (b60) {
                const u32 n = u32(s32(s16(rd16V(M, r24 + 6))));
                wr16V(M, r24 + (n << 2) + 42, col);
                wr16V(M, r24 + 6, u32(s32(s16(rd16V(M, r24 + 6)))) + 1u);
                b60 = 0;
            }
            // 7FCBEA2C
            if (col == L52 && s32(rd32V(M, kG + 0x268)) > 0) {
                L56 = u32(s32(s16(rd16V(M, rd32V(M, kG + 0x26C)))));
                const u32 dir = rd32V(M, kG + 0x25C);
                L52 = dir + u32(s32(s16(rd16V(M, rd32V(M, kG + 0x26C) + (dir << 1)))));
                const u32 dir2 = rd32V(M, kG + 0x25C);
                wr32V(M, kG + 0x26C, rd32V(M, kG + 0x26C) + (dir2 << 2));
                wr32V(M, kG + 0x268, rd32V(M, kG + 0x268) - 1u);
            }
        }
        // 7FCBEA8C
        d = rsingle(d + step);
        step = rsingle(step + double(k4));
        if (d > thr || d == thr) {
            ++k;
            thr = s2d(rd32V(M, kG + 0x3C + (k << 2)));
        }
        // 7FCBEAB0: f14..f17 += f18..f21, f22 = max of the four (ps_sel chain)
        for (int i = 0; i < 4; ++i) { f[i] = f[i] + f[i + 4]; p[i] = p[i] + p[i + 4]; }
        {
            const float a0 = fselF(f[0] - f[1], f[0], f[1]), a1 = fselF(p[0] - p[1], p[0], p[1]);
            const float b0 = fselF(f[2] - f[3], f[2], f[3]), b1 = fselF(p[2] - p[3], p[2], p[3]);
            f[8] = fselF(a0 - b0, a0, b0);
            p[8] = fselF(a1 - b1, a1, b1);
            f1a = b0; f1b = b1;  // RL-NX (Stage151): f1 as the guest leaves it (ps_sel at 7FCBEACC)
        }
        col += rd32V(M, kG + 0x25C);
        P += rd32V(M, kG + 0x25C) << 1;
        if (col != rd32V(M, kG + 0x264)) continue;
        // 7FCBEB0C: end of the span
        u32 r6 = rd32V(M, kG + 0x260);
        if (col != r6) {
            const s32 dir = s32(rd32V(M, kG + 0x25C));
            if (dir > 0) {
                if (s32(col) < 0) {
                    if (!(s32(r6) < 0)) r6 = 0;
                    wr32V(M, kG + 0x264, r6);
                    P = rd32V(M, kG + 0x248);
                } else {
                    const u32 w = rd16V(M, S + 52);
                    if (s32(col) < s32(w)) {
                        wr32V(M, kG + 0x264, s32(w) > s32(r6) ? r6 : w);
                        P = rd32V(M, S + 0x134) + ((col + u32(s32(row) * s32(rd16V(M, S + 52)))) << 1);
                    } else {
                        wr32V(M, kG + 0x264, r6);
                        P = rd32V(M, kG + 0x248);
                    }
                }
            } else {
                const u32 w = rd16V(M, S + 52);
                if (!(s32(col) < s32(w))) {
                    const u32 w1 = w - 1u;
                    wr32V(M, kG + 0x264, s32(w1) < s32(r6) ? r6 : w1);
                    P = rd32V(M, kG + 0x24C);
                } else if (s32(col) < 0) {
                    wr32V(M, kG + 0x264, r6);
                    P = rd32V(M, kG + 0x24C);
                } else {
                    if (!(s32(r6) > -1)) r6 = 0xFFFFFFFFu;
                    wr32V(M, kG + 0x264, r6);
                    P = rd32V(M, S + 0x134) + ((col + u32(s32(row) * s32(rd16V(M, S + 52)))) << 1);
                }
            }
            continue;
        }
        // 7FCBEC1C: next row through HeightTerrainNextRow; the locals it reads go back to the guest stack first
        wr32S(M, sp + 8, sp + 52);
        wr32S(M, sp + 12, sp + 60);
        wr32S(M, sp + 16, r24);
        wr32S(M, sp + 64, P);
        wr32S(M, sp + 88, col);
        wr32S(M, sp + 84, row);
        wr32S(M, sp + 52, L52);
        wr32S(M, sp + 56, L56);
        wr8S(M, sp + 60, b60);
        wr8S(M, sp + 61, b61);
        // RL-NX (Stage151): hand HeightTerrainNextRow the FP registers the loop wrote, as the PowerPC holds them
        // (f1, f14-f17 and f22, both halves). The final call returns without touching some of them, and the
        // walk's epilogue restores only ps0 (lfd), so f1 and those ps1 halves reach the caller as the interpreter
        // leaves them. The generated original flushes them only at its interrupt checks (irq-timing dependent).
        c.f[1] = s2d(fbits(f1a)); c.ps1[1] = s2d(fbits(f1b));
        for (int i = 0; i < 4; ++i) { c.f[14 + i] = s2d(fbits(f[i])); c.ps1[14 + i] = s2d(fbits(p[i])); }
        c.f[22] = s2d(fbits(f[8])); c.ps1[22] = s2d(fbits(p[8]));
        c.lr = 0x7FCBEC4Cu;
        c.r[1] = sp; c.r[3] = S; c.r[4] = sp + 64; c.r[5] = sp + 88; c.r[6] = sp + 84; c.r[9] = sp + 61; c.r[10] = sp + 56;
        r3 = f_7FCBE108_reg(c, S, sp + 64, sp + 88, sp + 84, sp + 61, sp + 56);
        fromCtx(c, f, p);
        if (!(r3 & 0xFFu)) break;
        col = rd32S(M, sp + 88); row = rd32S(M, sp + 84); P = rd32S(M, sp + 64);
        L52 = rd32S(M, sp + 52); L56 = rd32S(M, sp + 56);
        b60 = rd8S(M, sp + 60); b61 = rd8S(M, sp + 61);
        gqr = c.gqr[7];
        scale = g_psqLoadScale[(gqr >> 24) & 0x3F];
        bd = bandSetup(M, col, row, magic, k1, k2, k3);
        d = bd.d; step = bd.step; thr = bd.thr; k = bd.k;
    }
    // 7FCBED34: epilogue as the generated code leaves Ctx
    for (int i = 0; i < 10; ++i) c.r[22 + i] = rsave[i];
    for (int i = 0; i < 18; ++i) c.f[14 + i] = fsave[i];
    c.ps1[27] = s2d(fbits(k1)); c.ps1[28] = s2d(fbits(k2)); c.ps1[29] = s2d(fbits(k3)); c.ps1[30] = s2d(fbits(k4));
    c.lr = lr0;
    c.r[1] = sp0;
    c.r[3] = r3;
    c.r[4] = r3 & 0xFFu;
    return true;
}
}  // namespace

void hotTerrainWalkBoot() { s_walkDisabled = hotFunctionDisabled(0x7fcbe5f0u); }  // RL-NX (Stage150)
// RL-NX (Stage150): calls/fallbacks of the native walk for perfmon_switch.cpp [pm-150].
extern "C" void rlnxTerrainWalkTotals(uint64_t* out) {
    out[0] = s_walkCalls.load(std::memory_order_relaxed);
    out[1] = s_walkFallbacks.load(std::memory_order_relaxed);
}
void hle_HeightTerrainWalk(Ctx& c) {
#if defined(RL_NX_ORACLE)
    oracleProbe(0x7fcbe5f0u, c);
#endif
    if (hotMasterOn() && !s_walkDisabled && walkNative(c)) {
        if (g_oracleIo) logf("hot-oracle", "7FCBE5F0 ran native");
        else bump(s_walkCalls);
        return;
    }
    if (!g_oracleIo) bump(s_walkFallbacks);
    f_7FCBE5F0_orig(c);
}
}  // namespace rt
