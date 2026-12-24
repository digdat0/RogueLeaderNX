// RL-NX (Stage160): Native C++/NEON Model/Effect/Cull Spine + zlib inflate_fast + quadtree raycast.
// Hooks:
//   0x7FD5D6B0 hle_InflateFastHot     (zlib 1.1.3 inflate_fast pure leaf)
//   0x7FCACB4C hle_QuadtreeRaycastHot (recursive quadtree raycast)
//   0x7FD28AB0 hle_SubmeshBatchDrawHot (submesh VtxDesc/Array/Mtx/DisplayList batch loop)
//   0x7FD34F94 hle_MaterialSetupHot   (material/shader/TEV setup 8-key cache hit fast-path)
//   0x7FD24EF4 hle_BoneEvalHot        (skeletal animation bone eval fast-path)
//   0x7FD25E08 hle_ModelRenderHot     (model render early-out & deferred dispatch fast-path)
#include "funcs.h"
#include "runtime.h"
#include "native_span.h"
#include "hw/gx_fifo.h" // RL-NX (Stage166): gxNativeFifoReady / gxNativeFifoAppend for GXLoadTexObjHot & BillboardQuadDrawHot
#include <cmath>
#include <cstdlib> // RL-NX (Stage167): getenv
#include <cstring>
#if defined(__aarch64__) || defined(RL_NX_PC_NEON)
#include <arm_neon.h>
#endif

namespace rt {
namespace {

static inline const u8* spineRead(u32 a, u32 n) noexcept {
    if (inArenaN(a, n)) [[likely]] return arenaPtr(a);
    const u32 o = a - kVmStart;
    if (o < kVmLen && (o & 0xFFFu) + n <= 0x1000u) [[likely]] {
        if (const u8* pg = g_vmRead[o >> 12]) [[likely]] return pg + (o & 0xFFFu);
    }
    return nativeSpan(a, n, false);
}

static inline u8* spineWrite(u32 a, u32 n) noexcept {
    if (inArenaN(a, n)) [[likely]] return arenaPtr(a);
    const u32 o = a - kVmStart;
    if (o < kVmLen && (o & 0xFFFu) + n <= 0x1000u) [[likely]] {
        if (u8* pg = g_vmWrite[o >> 12]) [[likely]] return pg + (o & 0xFFFu);
    }
    return nativeSpan(a, n, true);
}

static constexpr u32 kInflateMask[17] = {
    0x0000u, 0x0001u, 0x0003u, 0x0007u, 0x000Fu, 0x001Fu, 0x003Fu, 0x007Fu, 0x00FFu,
    0x01FFu, 0x03FFu, 0x07FFu, 0x0FFFu, 0x1FFFu, 0x3FFFu, 0x7FFFu, 0xFFFFu
};

}  // namespace

// ============================================================================
// 1. 0x7FD5D6B0: zlib 1.1.3 inflate_fast (pure leaf)
// ============================================================================
void hle_InflateFastHot(Ctx& c) {
#if defined(RL_NX_ORACLE)
    oracleProbe(0x7FD5D6B0u, c);
#endif
    if (g_trace || RT_WATCHING() || g_irqPending) [[unlikely]] {
        f_7FD5D6B0_orig(c);
        return;
    }
    const u32 bl = c.r[3], bd = c.r[4], tlAddr = c.r[5], tdAddr = c.r[6], sAddr = c.r[7], zAddr = c.r[8];
    if (bl > 16u || bd > 16u) {
        f_7FD5D6B0_orig(c);
        return;
    }
    u8* sPtr = spineWrite(sAddr, 0x38u);
    u8* zPtr = spineWrite(zAddr, 0x1Cu);
    if (!sPtr || !zPtr) {
        f_7FD5D6B0_orig(c);
        return;
    }
    const u32 winStart = ld32be(sPtr + 0x28u);
    const u32 winEnd   = ld32be(sPtr + 0x2Cu);
    const u32 sRead    = ld32be(sPtr + 0x30u);
    const u32 sWrite   = ld32be(sPtr + 0x34u);
    const u32 zNextIn  = ld32be(zPtr + 0x00u);
    const u32 zAvailIn = ld32be(zPtr + 0x04u);
    if (winEnd <= winStart || sWrite < winStart || sWrite > winEnd) {
        f_7FD5D6B0_orig(c);
        return;
    }
    const u32 winLen = winEnd - winStart;
    u8* winHost = spineWrite(winStart, winLen);
    const u8* inHost = zAvailIn ? spineRead(zNextIn, zAvailIn) : nullptr;
    // Huffman tables must be contiguous in MEM1/VM for direct host indexing.
    // Check that tl/td start in MEM1 (almost always true for zlib inflate_blocks heap).
    if (!winHost || (zAvailIn && !inHost) || !inArenaN(tlAddr, (1u << bl) * 8u) || !inArenaN(tdAddr, (1u << bd) * 8u)) {
        f_7FD5D6B0_orig(c);
        return;
    }
    const u8* tlBase = arenaPtr(tlAddr);
    const u8* tdBase = arenaPtr(tdAddr);
    u32 b = ld32be(sPtr + 0x20u);
    u32 k = ld32be(sPtr + 0x1Cu);
    const u8* p = inHost;
    u32 n = zAvailIn;
    u8* q = winHost + (sWrite - winStart);
    u8* const wBegin = winHost;
    u8* const wEnd   = winHost + winLen;
    u32 m = (sWrite < sRead) ? (sRead - sWrite - 1u) : (winEnd - sWrite);
    const u32 ml = kInflateMask[bl];
    const u32 md = kInflateMask[bd];

    auto finish = [&](u32 retCode) {
        u32 consumed = u32(p - inHost);
        u32 cBytes = k >> 3;
        if (cBytes > consumed) cBytes = consumed;
        k -= cBytes << 3;
        p -= cBytes;
        n += cBytes;
        const u32 newNextIn = zNextIn + u32(p - inHost);
        const u32 totalIn = ld32be(zPtr + 0x08u) + (newNextIn - zNextIn);
        st32be(sPtr + 0x20u, b);
        st32be(sPtr + 0x1Cu, k);
        st32be(zPtr + 0x04u, n);
        st32be(zPtr + 0x08u, totalIn);
        st32be(zPtr + 0x00u, newNextIn);
        st32be(sPtr + 0x34u, winStart + u32(q - wBegin));
        c.r[3] = retCode;
    };

    // Standard zlib 1.1.3 inflate_fast loop operating directly on host pointers.
    do {
        while (k < 20u) {
            if (!n) { finish(0u); return; }
            n--;
            b |= u32(*p++) << k;
            k += 8u;
        }
        const u8* t = tlBase + ((b & ml) << 3);
        u32 e = t[0];
        if (e == 0u) {
            const u32 bits = t[1];
            b >>= bits;
            k -= bits;
            *q++ = u8(ld32be(t + 4u));
            m--;
            continue;
        }
        for (;;) {
            const u32 bits = t[1];
            b >>= bits;
            k -= bits;
            if (e & 16u) {
                e &= 15u;
                u32 len = ld32be(t + 4u) + (b & kInflateMask[e]);
                b >>= e;
                k -= e;
                while (k < 15u) {
                    if (!n) { finish(0u); return; }
                    n--;
                    b |= u32(*p++) << k;
                    k += 8u;
                }
                t = tdBase + ((b & md) << 3);
                e = t[0];
                for (;;) {
                    const u32 dbits = t[1];
                    b >>= dbits;
                    k -= dbits;
                    if (e & 16u) {
                        e &= 15u;
                        while (k < e) {
                            if (!n) { finish(0u); return; }
                            n--;
                            b |= u32(*p++) << k;
                            k += 8u;
                        }
                        const u32 dist = ld32be(t + 4u) + (b & kInflateMask[e]);
                        b >>= e;
                        k -= e;
                        m -= len;
                        u8* r = q - dist;
                        if (u32(q - wBegin) < dist) {
                            // Wrap around sliding window
                            r += winLen;
                            if (u32(wEnd - r) < len) {
                                u32 first = u32(wEnd - r);
                                len -= first;
                                do { *q++ = *r++; } while (--first);
                                r = wBegin;
                            }
                        }
                        if (dist >= 8u && q - r >= 8) {
                            while (len >= 8u) {
                                memcpy(q, r, 8);
                                q += 8; r += 8; len -= 8u;
                            }
                        }
                        while (len--) *q++ = *r++;
                        break;
                    } else if ((e & 64u) == 0u) {
                        const u32 baseOff = ld32be(t + 4u);
                        t += (baseOff + (b & kInflateMask[e])) << 3;
                        e = t[0];
                    } else {
                        // Invalid distance code -> fall back to original for exact z->msg pointer
                        f_7FD5D6B0_orig(c);
                        return;
                    }
                }
                break;
            }
            if ((e & 64u) == 0u) {
                const u32 baseOff = ld32be(t + 4u);
                t += (baseOff + (b & kInflateMask[e])) << 3;
                e = t[0];
                if (e == 0u) {
                    const u32 lbits = t[1];
                    b >>= lbits;
                    k -= lbits;
                    *q++ = u8(ld32be(t + 4u));
                    m--;
                    break;
                }
            } else if (e & 32u) {
                finish(1u); // Z_STREAM_END
                return;
            } else {
                // Invalid literal/length code -> fall back to original for exact z->msg pointer
                f_7FD5D6B0_orig(c);
                return;
            }
        }
    } while (m >= 258u && n >= 10u);
    finish(0u);
}

// ============================================================================
// 2. 0x7FCAC880 & 0x7FCACB4C: Quadtree Node Object-List Walker + Recursive Raycast
// ============================================================================
// RL-NX (Stage165): Native bit-exact HLE for 0x7FCAC880 (spatial-grid object-list walker,
// collapses 460B + 96B + 96B word-by-word ctr loops to memcpy and avoids psqStoreQF).
static inline void copyGuestBytes(u8* M, u32 dst, u32 src, u32 bytes) noexcept {
    if (u8* dp = spineWrite(dst, bytes)) {
        if (const u8* sp = spineRead(src, bytes)) [[likely]] {
            std::memcpy(dp, sp, bytes);
            return;
        }
    }
    for (u32 off = 0u; off < bytes; off += 4u) {
        wr32F(M, dst + off, rd32F(M, src + off));
    }
}

static u32 quadtreeNodeWalkNative(Ctx& c, u8* M, u32 node, u32 rayOrigin, u32 rayDir,
                                  u32 flags, u32 hitRes, u32 tagArg1, u32 tagArg2,
                                  float curT, float radius) {
    const u32 savedLr = c.lr;
    const u32 savedSp = c.r[1];
    // Guest stack frame (0x150): scaledDir at sp+0x2C, bestHit at sp+0x38 (96B), tmpHit at sp+0x98 (96B).
    const u32 sp = savedSp - 0x150u;
    wr32S(M, sp, savedSp);
    c.r[1] = sp;

    const u32 scaledDirAddr = sp + 0x2Cu;
    const u32 bestHitAddr = sp + 0x38u;
    const u32 tmpHitAddr = sp + 0x98u;

    const float dx0 = bflt(rd32F(M, rayDir + 0u));
    const float dy0 = bflt(rd32F(M, rayDir + 4u));
    const float dz0 = bflt(rd32F(M, rayDir + 8u));
    float sdx = dx0 * curT;
    float sdy = dy0 * curT;
    float sdz = dz0 * curT;
    wr32S(M, scaledDirAddr + 0u, fbits(sdx));
    wr32S(M, scaledDirAddr + 4u, fbits(sdy));
    wr32S(M, scaledDirAddr + 8u, fbits(sdz));

    const float zeroF = bflt(rd32S(M, 0x80098FE4u));
    const bool skipDetail = (flags & 0x10u) != 0u;
    u32 anyHit = 0u;
    u32 entry = rd32F(M, node + 0x2Cu);

    while (entry != 0u) {
        const u32 obj = rd32F(M, entry + 0x0Cu);
        if (s16(rd16F(M, obj + 0x7Au)) == 0) {
            c.r[3] = obj;
            c.r[4] = tagArg1;
            c.r[5] = tagArg2;
            c.lr = 0x7FCAC928u;
            f_7FC0D820(c);
            if ((c.r[3] & 0xFFu) != 0u) {
                u32 hit;
                if (radius == zeroF) {
                    c.r[3] = rayOrigin; c.r[4] = scaledDirAddr; c.r[5] = obj;
                    c.r[6] = flags; c.r[7] = tmpHitAddr;
                    c.lr = 0x7FCAC954u;
                    hit = f_7FCAC1D0_reg(c, rayOrigin, scaledDirAddr, obj, flags, tmpHitAddr);
                } else {
                    c.r[3] = rayOrigin; c.r[4] = scaledDirAddr; c.r[5] = obj;
                    c.r[6] = flags; c.r[7] = tmpHitAddr;
                    c.f[1] = c.ps1[1] = s2d(fbits(radius));
                    c.lr = 0x7FCAC978u;
                    hit = f_7FCAC4EC_reg(c, rayOrigin, scaledDirAddr, obj, flags, tmpHitAddr, radius);
                }
                if ((hit & 0xFFu) != 0u) {
                    if (!skipDetail) {
                        const u32 objC8 = rd32F(M, obj + 0xC8u);
                        const u32 savedHitWord = rd32S(M, sp + 0xDCu);
                        bool calledDetail = false;
                        if (objC8 != 0u) {
                            c.lr = 0x7FCAC9A4u;
                            const u32 meshOk = f_7FC12260_reg(c, objC8, c.r[4]);
                            if (meshOk != 0u) {
                                calledDetail = true;
                                if (radius == zeroF) {
                                    c.r[3] = rayOrigin; c.r[4] = rayDir; c.r[5] = obj;
                                    c.r[6] = flags; c.r[7] = 0u; c.r[8] = tmpHitAddr;
                                    c.f[1] = c.ps1[1] = s2d(fbits(curT));
                                    c.lr = 0x7FCAC9D4u;
                                    hit = f_7FCAB680_reg(c, rayOrigin, rayDir, obj, flags, 0u, tmpHitAddr, curT);
                                } else {
                                    c.r[3] = rayOrigin; c.r[4] = rayDir; c.r[5] = obj;
                                    c.r[6] = flags; c.r[7] = 0u; c.r[8] = tmpHitAddr;
                                    c.f[1] = c.ps1[1] = s2d(fbits(curT));
                                    c.f[2] = c.ps1[2] = s2d(fbits(radius));
                                    c.lr = 0x7FCACA00u;
                                    hit = f_7FCAAB08_reg(c, rayOrigin, rayDir, obj, flags, 0u, tmpHitAddr, curT, radius);
                                }
                            }
                        }
                        if (!calledDetail) {
                            copyGuestBytes(M, 0x7FDF4F9Cu, 0x7FDF4C04u, 460u);
                        }
                        wr32S(M, sp + 0xDCu, savedHitWord);
                    } else {
                        copyGuestBytes(M, 0x7FDF4F9Cu, 0x7FDF4C04u, 460u);
                    }
                    if ((hit & 0xFFu) != 0u) {
                        copyGuestBytes(M, bestHitAddr, tmpHitAddr, 96u);
                        const float hitT = bflt(rd32S(M, sp + 0xD4u));
                        curT = curT * hitT;
                        sdx = sdx * hitT;
                        sdy = sdy * hitT;
                        sdz = sdz * hitT;
                        wr32S(M, scaledDirAddr + 0u, fbits(sdx));
                        wr32S(M, scaledDirAddr + 4u, fbits(sdy));
                        wr32S(M, scaledDirAddr + 8u, fbits(sdz));
                        anyHit = 1u;
                        if (curT == zeroF) break;
                    }
                }
            }
        }
        entry = rd32F(M, entry + 0x08u);
    }

    if ((anyHit & 0xFFu) != 0u) {
        copyGuestBytes(M, hitRes, bestHitAddr, 96u);
    }
    c.r[1] = savedSp;
    c.lr = savedLr;
    c.r[3] = anyHit;
    return anyHit;
}

void hle_QuadtreeNodeWalkHot(Ctx& c) {
#if defined(RL_NX_ORACLE)
    oracleProbe(0x7FCAC880u, c);
#endif
    if (g_trace || RT_WATCHING()) [[unlikely]] {
        f_7FCAC880_orig(c);
        return;
    }
    u8* const M = memBase();
    // RL-NX (Stage167): the original's LR save in the caller's frame and its r4/f2 results (oracle: this entry differed
    // in exactly those). The raycast calls quadtreeNodeWalkNative directly and never reads them.
    const u32 sp0 = c.r[1], node = c.r[3], origin = c.r[4], dir = c.r[5];
    const float t0 = bflt(d2s(c.f[1])), radius = bflt(d2s(c.f[2]));
    wr32S(M, sp0 + 4u, c.lr);
    c.r[4] = 0x7FDF0000u;
    c.f[2] = c.ps1[2] = s2d(fbits(bflt(rd32F(M, dir + 8u)) * t0));
    const u32 hit = quadtreeNodeWalkNative(c, M, node, origin, dir, c.r[6], c.r[7], c.r[8], c.r[9], t0, radius);
    if ((hit & 0xFFu) != 0u) {
        c.r[4] = sp0 - 0x150u + 0x90u;
        c.f[2] = c.ps1[2] = s2d(rd32S(M, sp0 - 0x150u + 0x34u));
    }
}

static u32 quadtreeRaycastRec(Ctx& c, u8* M, u32 node, u32 rayOrigin, u32 rayDir,
                              u32 r6, u32 hitRes, u32 r8, u32 r9, float rayT, float radius) {
    float curT = rayT;
    const float origT = rayT;
    u32 hit = 0u;
    const float zeroF = bflt(rd32S(M, 0x80098FE4u));
    // RL-NX (Stage160): Allocate guest stack frame BEFORE any child call so child stw r0,4(r1) never clobbers caller LR.
    const u32 savedSp = c.r[1];
    const u32 scaledAddr = savedSp - 0x20u;
    c.r[1] = savedSp - 0x40u;

    if (rd32F(M, node + 0x2Cu) != 0u) {
        hit = quadtreeNodeWalkNative(c, M, node, rayOrigin, rayDir, r6, hitRes, r8, r9, curT, radius);
        if ((hit & 0xFFu) != 0u) {
            const float ht = bflt(rd32F(M, hitRes + 0x3Cu));
            curT = curT * ht;
            if (curT == zeroF) {
                c.r[1] = savedSp;
                return 1u;
            }
        }
    }

    const float dx = bflt(rd32F(M, rayDir + 0u));
    const float dy = bflt(rd32F(M, rayDir + 4u));
    const float dz = bflt(rd32F(M, rayDir + 8u));
    auto writeScaled = [&](float t) {
        wr32S(M, scaledAddr + 0u, fbits(dx * t));
        wr32S(M, scaledAddr + 4u, fbits(dy * t));
        wr32S(M, scaledAddr + 8u, fbits(dz * t));
    };
    writeScaled(curT);

    for (u32 i = 0u; i < 4u; ++i) {
        const u32 child = rd32F(M, node + i * 4u);
        if (!child) continue;
        c.r[3] = child; c.r[4] = rayOrigin; c.r[5] = scaledAddr;
        c.f[1] = s2d(fbits(radius)); c.ps1[1] = c.f[1];
        c.lr = 0x7FCACC48u;
        f_7FC09B68(c);
        if ((c.r[3] & 0xFFu) == 0u) continue;

        const u32 childHit = quadtreeRaycastRec(c, M, child, rayOrigin, rayDir, r6, hitRes, r8, r9, curT, radius);
        if ((childHit & 0xFFu) == 0u) continue;

        const float ht = bflt(rd32F(M, hitRes + 0x3Cu));
        curT = curT * ht;
        if (curT == zeroF) {
            c.r[1] = savedSp;
            return 1u;
        }
        hit = 1u;
        writeScaled(curT);
    }

    c.r[1] = savedSp;
    if ((hit & 0xFFu) != 0u) {
        const float dist = bflt(rd32F(M, hitRes + 0x40u));
        wr32F(M, hitRes + 0x3Cu, fbits(dist / origT));
    }
    return hit;
}

void hle_QuadtreeRaycastHot(Ctx& c) {
#if defined(RL_NX_ORACLE)
    oracleProbe(0x7FCACB4Cu, c);
#endif
    if (g_trace || RT_WATCHING() || g_irqPending) [[unlikely]] {
        f_7FCACB4C_orig(c);
        return;
    }
    u8* const M = memBase();
    const u32 savedLr = c.lr;
    const u32 res = quadtreeRaycastRec(c, M, c.r[3], c.r[4], c.r[5], c.r[6], c.r[7], c.r[8], c.r[9],
                                       bflt(d2s(c.f[1])), bflt(d2s(c.f[2])));
    c.r[3] = res;
    c.lr = savedLr;
}

// ============================================================================
// 3. 0x7FD34F94: Material / Shader / TEV Setup (8-key cache hit fast-path)
// ============================================================================
void hle_MaterialSetupHot(Ctx& c) {
#if defined(RL_NX_ORACLE)
    oracleProbe(0x7FD34F94u, c);
#endif
    if (g_trace || RT_WATCHING() || g_irqPending) [[unlikely]] {
        f_7FD34F94_orig(c);
        return;
    }
    u8* const M = memBase();
    const u32 mat = c.r[3];
    const u32 rgba = c.r[4];
    const u32 hasVtxCol = c.r[5];
    const u32 origLightEnv = c.r[6];
    u32 lightEnv = origLightEnv;
    const u32 shaderVar = c.r[7];
    const u32 flag8 = c.r[8];
    const double blendF = c.f[1];
    const u32 savedSp = c.r[1];
    const u32 savedLr = c.lr;

    const u32 matFlags = rd32F(M, mat + 0x14u);
    const u32 st = rd32S(M, 0x8009ADA0u + 0xFFFFB468u); // *(u32*)0x80096208

    // RL-NX (Stage162): Early-exit before calling f_7FD3441C_reg / f_7FD33C94_reg when cached material/keys
    // don't match (submesh 0 of every material group), avoiding 2 wasted child calls on cache misses.
    if (rd32F(M, st + 0x28u) != mat ||
        s32(rd32F(M, st + 0x34u)) != s32(hasVtxCol) ||
        s32(rd32F(M, st + 0x3Cu)) != s32(shaderVar) ||
        s2d(rd32F(M, st + 0x38u)) != blendF) {
        f_7FD34F94_orig(c);
        return;
    }

    // Compute desired blendMode (r20)
    u32 blendMode;
    if (matFlags & 0x8000u) {
        blendMode = 2u;
    } else if ((matFlags & 0x4000u) || rd8F(M, rgba + 3u) < 0xFFu) {
        blendMode = 1u;
    } else {
        blendMode = 0u;
    }

    // Fast-path requires blendMode already cached at st+0x44 AND no Z-mode change!
    if (s32(blendMode) != s32(rd32F(M, st + 0x44u))) {
        f_7FD34F94_orig(c);
        return;
    }

    auto fallbackOrig = [&]() {
        c.r[1] = savedSp;
        c.r[3] = mat; c.r[4] = rgba; c.r[5] = hasVtxCol;
        c.r[6] = origLightEnv; c.r[7] = shaderVar; c.r[8] = flag8;
        c.f[1] = blendF; c.lr = savedLr;
        f_7FD34F94_orig(c);
    };

    c.r[1] = savedSp - 0x20u;
    const u32 zWriteBase = (blendMode == 0u) ? 1u : (f_7FD3441C_reg(c, rd32S(M, 0x8009ADA0u + 0xFFFFB460u)) & 0xFFu);
    u32 zWrite = (zWriteBase != 0u) ? 1u : 0u;
    if (matFlags & 0x00400000u) zWrite = 0u;

    const u32 zFunc = f_7FD33C94_reg(c, rd32S(M, 0x8009ADA0u + 0xFFFFB460u));
    if (s32(zFunc) != s32(rd32F(M, st + 0x48u)) || (zWrite & 0xFFu) != rd8F(M, st + 0x4Cu)) {
        fallbackOrig();
        return;
    }

    // Compute r31 (isTinted: any RGB < 0xFF)
    const u32 r31 = (rd8F(M, rgba) < 0xFFu || rd8F(M, rgba + 1u) < 0xFFu || rd8F(M, rgba + 2u) < 0xFFu) ? 1u : 0u;
    const u32 r21 = (matFlags & 0x0002u) ? 1u : 0u;

    // Effective lightEnv (r27)
    if (s32(rd32F(M, mat + 0x10u)) != 28 && lightEnv != 0u) {
        if (rd8F(M, lightEnv + 0xF0u) == 0u || r21 != 0u || (matFlags & 0x00040000u) != 0u) {
            lightEnv = 0u;
        }
    }

    // Compute r30 (fog/shadow enable) and r23 (st+0xE4)
    const u32 r4Ptr = rd32S(M, 0x8009ADA0u + 0xFFFFB3E0u);
    const s32 mode4 = s32(rd32F(M, r4Ptr));
    const u32 r23 = rd32F(M, st + 0xE4u);
    u32 r30 = 0u;
    if (mode4 == 1) {
        if ((flag8 & 0xFFu) != 0u) r30 = 1u;
        else {
            const double fa = s2d(rd32F(M, r4Ptr + 0xACu));
            const double fb = s2d(rd32S(M, 0x8009EA20u + 0xFFFFC47Cu));
            r30 = (fa > fb) ? 1u : 0u;
        }
    } else if (mode4 == 2) {
        r30 = 1u;
    } else if (mode4 == 0) {
        r30 = 0u;
    } else {
        fallbackOrig();
        return;
    }
    if (matFlags & 0x00020000u) r30 = 0u;

    // Check all 8 cache keys at st+0x28..+0x5C BEFORE calling f_7FD2CBA4/CA50.
    if (rd32F(M, st + 0x28u) == mat &&
        rd32F(M, st + 0x2Cu) == lightEnv &&
        rd32F(M, st + 0x30u) == r23 &&
        rd8F(M, st + 0x4Du) == (r30 & 0xFFu) &&
        s32(rd32F(M, st + 0x34u)) == s32(hasVtxCol) &&
        s32(rd32F(M, st + 0x3Cu)) == s32(shaderVar) &&
        rd8F(M, st + 0x5Cu) == (r31 & 0xFFu) &&
        s2d(rd32F(M, st + 0x38u)) == blendF) [[likely]] {
        c.r[3] = 0u; c.r[4] = rgba; c.lr = 0x7FD35174u;
        (void)f_7FD2CBA4_reg(c, 0u, rgba);
        const u32 m1f = rd8F(M, mat + 0x1Fu);
        c.r[3] = 1u; c.r[4] = m1f; c.lr = 0x7FD35180u;
        (void)f_7FD2CA50_reg(c, 1u, m1f);
        const u32 gCtx = rd32S(M, 0x8009ADA0u + 0xFFFFB460u);
        c.lr = 0x7FD352C4u;
        const double sc = s2d(fbits(f_7FD341C8_reg(c, gCtx)));
        const double m28 = s2d(rd32F(M, mat + 0x28u));
        const double ret = rsingle(m28 * sc);
        c.f[1] = c.ps1[1] = ret;
        c.r[3] = gCtx;
        c.r[1] = savedSp;
        c.lr = savedLr;
        return;
    }

    fallbackOrig();
}

// ============================================================================
// 4. 0x7FD28AB0: Submesh Batch Draw
// ============================================================================
void hle_SubmeshBatchDrawHot(Ctx& c) {
#if defined(RL_NX_ORACLE)
    oracleProbe(0x7FD28AB0u, c);
#endif
    if (g_trace || RT_WATCHING() || g_irqPending) [[unlikely]] {
        f_7FD28AB0_orig(c);
        return;
    }
    u8* const M = memBase();
    const u32 savedLr = c.lr;
    const u32 sp = c.r[1];
    const u32 strideTbl = c.r[3];
    u32 entryPtr = c.r[4];
    const u32 count = c.r[5];
    const u32 rgbaPtr = c.r[6];
    const u32 matPtr = c.r[7];
    const u32 useIdxMtx = c.r[8] & 0xFFu;
    const u32 nrmMtxBase = c.r[9];
    const u32 nrmMtxStride = c.r[10];
    const float matBlend = bflt(d2s(c.f[1]));
    const u32 renderFlags = rd32S(M, sp + 0x08u);
    const u32 lightEnv = rd32S(M, sp + 0x0Cu);
    const u32 shaderVar = rd32S(M, sp + 0x10u);
    const u32 flag100 = renderFlags & 0x100u;
    const u32 flag008 = renderFlags & 0x08u;
    // RL-NX (Stage160): Allocate guest stack frame so child callees' stw r0,4(r1) never clobbers caller LR.
    c.r[1] = sp - 0x20u;

    u32 lastVtxFmt = 0xFFFFu;
    const float oneF = bflt(rd32S(M, 0x8009EA20u + 0xFFFFC0B0u));
    float f28 = oneF, f29 = oneF;

    for (u32 i = 0u; i < count; ++i, entryPtr += 8u) {
        const u32 sub = rd32F(M, entryPtr);
        const u32 geom = rd32F(M, sub + 4u);
        const u32 vtxFmt = rd16F(M, geom + 4u);
        __builtin_prefetch(M + rd32F(M, geom + 0x24u), 0, 3); // RL-NX (Stage167): display list tag byte, read below

        if (vtxFmt != lastVtxFmt) {
            lastVtxFmt = vtxFmt;
            c.lr = 0x7FD28B44u;
            (void)f_800322F4_reg(c); // GXClearVtxDesc
            auto setDesc = [&](u32 attr, u32 type) {
                c.r[3] = attr; c.r[4] = type;
                hle_VertexDescriptorHot(c);
            };
            if (vtxFmt & 0x2000u) setDesc(0u, 1u);
            setDesc(9u, (vtxFmt & 1u) ? 3u : 2u);
            setDesc((vtxFmt & 0x1000u) ? 25u : 10u, (vtxFmt & 2u) ? 3u : 2u); // RL-NX (Stage161c): fix inverted GX_VA_NRM(10)/GX_VA_NBT(25) polarity
            if (vtxFmt & 0x4000u) setDesc(11u, (vtxFmt & 4u) ? 3u : 2u);
            if (vtxFmt & 0x8000u) setDesc(13u, (vtxFmt & 8u) ? 3u : 2u);
        }

        const u32 dlAddr = rd32F(M, geom + 0x24u);
        const u32 dlTag = rd8F(M, dlAddr) & 7u;
        auto setArr = [&](u32 attr, u32 ptr, u32 stride) {
            c.r[3] = attr; c.r[4] = ptr; c.r[5] = stride;
            hle_GxArrayNative(c);
        };
        setArr(9u, rd32F(M, geom + 0x10u), rd8F(M, strideTbl + dlTag));
        setArr((vtxFmt & 0x1000u) ? 25u : 10u, rd32F(M, geom + 0x14u), rd8F(M, strideTbl + dlTag + 8u)); // RL-NX (Stage161c): fix inverted GX_VA_NRM(10)/GX_VA_NBT(25) polarity
        if (const u32 clrPtr = rd32F(M, geom + 0x18u)) setArr(11u, clrPtr, 4u);
        if (const u32 texPtr = rd32F(M, geom + 0x1Cu)) setArr(13u, texPtr, rd8F(M, strideTbl + dlTag + 16u));

        wr8F(M, rgbaPtr + 3u, rd8F(M, entryPtr + 4u));
        u32 r8Flag = 0u;
        if (flag100) {
            const u32 pMode = rd32S(M, 0x8009ADA0u + 0xFFFFB3E0u);
            if (s32(rd32F(M, pMode)) == 1) r8Flag = 1u;
        }
        if (flag008) {
            f29 = oneF;
        } else {
            c.r[3] = matPtr; c.r[4] = rgbaPtr; c.r[5] = (vtxFmt & 0x4000u) ? 1u : 0u;
            c.r[6] = lightEnv; c.r[7] = shaderVar; c.r[8] = r8Flag;
            c.f[1] = s2d(fbits(matBlend));
            c.lr = 0x7FD28D30u;
            hle_MaterialSetupHot(c);
            f29 = bflt(d2s(c.f[1]));
        }

        if (useIdxMtx) {
            const u32 mtxCount = rd16F(M, geom);
            if (mtxCount == 0u) {
                c.lr = 0x7FD28D50u;
                (void)f_8003785C_reg(c, 0u);
                const u32 idx = rd16F(M, sub + 8u);
                c.r[3] = idx; c.r[4] = 0u; hle_GxPositionIndexed(c);
                if (f29 != oneF) {
                    c.lr = 0x7FD28D7Cu;
                    f_7FD27240_reg(c, nrmMtxBase + idx * nrmMtxStride, 0u, f29);
                } else {
                    c.r[3] = idx; c.r[4] = 0u; hle_GxNormalIndexed(c);
                }
                c.r[3] = idx; c.r[4] = 0x1Eu; c.r[5] = 0u; hle_GxTextureIndexed(c);
            } else {
                const u32 mtxArr = rd32F(M, geom + 0x0Cu);
                const bool scaled = (f29 != oneF);
                for (u32 j = 0u; j < mtxCount; ++j) {
                    const u32 idx = rd16F(M, mtxArr + j * 2u);
                    const u32 slot = j * 3u;
                    c.r[3] = idx; c.r[4] = slot; hle_GxPositionIndexed(c);
                    if (scaled) {
                        c.lr = 0x7FD28DE4u;
                        f_7FD27240_reg(c, nrmMtxBase + idx * nrmMtxStride, slot, f29);
                    } else {
                        c.r[3] = idx; c.r[4] = slot; hle_GxNormalIndexed(c);
                    }
                }
                const u32 lastIdx = rd16F(M, mtxArr + (mtxCount - 1u) * 2u);
                c.r[3] = lastIdx; c.r[4] = 0x1Eu; c.r[5] = 0u; hle_GxTextureIndexed(c);
            }
        } else if (f28 != f29) {
            f28 = f29;
            c.lr = 0x7FD28EA0u;
            f_7FD272B4_reg(c, strideTbl + 0x18u, 0u, f29);
        }

        c.r[3] = 0u; hle_GxCurrentMatrix(c);
        c.r[3] = dlAddr; c.r[4] = rd32F(M, geom + 0x28u);
        c.lr = 0x7FD28EB4u;
        hle_GxDisplayListNative(c);
    }
    c.r[1] = sp;
    c.lr = savedLr;
}

// ============================================================================
// 5. 0x7FD24EF4: Skeletal Animation Evaluation (full native C++/NEON 0/1-ch loop)
// ============================================================================
void hle_BoneEvalHot(Ctx& c) {
#if defined(RL_NX_ORACLE)
    oracleProbe(0x7FD24EF4u, c);
#endif
    if (g_trace || RT_WATCHING() || g_irqPending) [[unlikely]] {
        f_7FD24EF4_orig(c);
        return;
    }
    u8* const M = memBase();
    const u32 inst = c.r[3];
    // Bail to original if any per-bone callback is registered (rare).
    if (rd32F(M, inst + 0x18Cu) || rd32F(M, inst + 0x190u) ||
        rd32F(M, inst + 0x19Cu) || rd32F(M, inst + 0x1A0u)) [[unlikely]] {
        f_7FD24EF4_orig(c);
        return;
    }
    const u32 skelWrap = rd32F(M, inst + 0x148u);
    const u32 skelData = skelWrap ? rd32F(M, skelWrap) : 0u;
    const u32 cmdBase = skelData ? rd32F(M, skelData) : 0u;
    if (!cmdBase) {
        f_7FD24EF4_orig(c);
        return;
    }
    // Collect active animation channels (0..7)
    const u32 orderPtr = rd32F(M, inst + 0x140u);
    const u32 activeMask = rd8F(M, inst + 0x183u);
    const float zeroF = bflt(rd32S(M, 0x8009AA84u));
    u32 activeCount = 0u;
    u8 activeCh[8];
    for (u32 i = 0u; i < 8u; ++i) {
        const u32 chIdx = orderPtr ? rd8F(M, orderPtr + i) : i;
        if ((activeMask & (1u << chIdx)) != 0u) {
            const float w = bflt(rd32F(M, inst + chIdx * 40u + 0x24u));
            if (w != zeroF) {
                activeCh[activeCount++] = u8(chIdx);
            }
        }
    }
    // Multi-channel blending (>1 active channel) falls back cleanly to original.
    if (activeCount > 1u) {
        f_7FD24EF4_orig(c);
        return;
    }
    const u8 chIdx = (activeCount == 0u) ? 0u : activeCh[0];
    wr8F(M, 0xE0000000u, chIdx);
    if (rd16F(M, cmdBase) == 0xFFFFu) return;

    const u32 savedSp = c.r[1];
    const u32 savedLr = c.lr;
    c.r[1] = savedSp - 0x20u;

    const float oneF = bflt(rd32S(M, 0x8009AA88u));
    const u32 nodeArrBase  = rd32F(M, inst + u32(chIdx) * 40u + 0x00u);
    const u32 jointArrBase = rd32F(M, inst + u32(chIdx) * 40u + 0x04u);
    const u32 nodeMetaBase  = rd32F(M, skelData + 0x30u);
    const u32 jointMetaBase = rd32F(M, skelData + 0x38u);
    const u32 outBase = rd32F(M, inst + 0x14Cu);

    u32 parentIdx = 0u;
    u32 outIdx = 0u;
    for (u32 cmdPtr = cmdBase;; cmdPtr += 2u) {
        const u32 cmd = rd16F(M, cmdPtr);
        if (cmd == 0xFFFFu) break;
        if (cmd & 0x8000u) {
            parentIdx = cmd & 0x3FFFu;
            continue;
        }
        const u32 boneId = cmd & 0x3FFFu;
        // RL-NX (Stage168): hints for the next bone while this one is computed. The rotation order in the metadata table was
        // the largest stall here (0.045 ms/frame in 4931). A parent marker (0x8000) always has a command after it.
        {
            u32 ahead = rd16F(M, cmdPtr + 2u);
            if (ahead != 0xFFFFu && (ahead & 0x8000u)) ahead = rd16F(M, cmdPtr + 4u);
            if (!(ahead & 0x8000u)) {
                const u32 id = ahead & 0x3FFFu;
                const bool joint = (ahead & 0x4000u) != 0u;
                const u32 meta = joint ? jointMetaBase + id * 84u + 0x50u : nodeMetaBase + id * 104u + 0x64u;
                const u32 bone = joint ? jointArrBase + id * 80u : nodeArrBase + id * 100u;
                __builtin_prefetch(M + meta, 0, 3);
                __builtin_prefetch(M + bone, 0, 3);
                __builtin_prefetch(M + bone + 64u, 0, 3);
            }
        }
        if (cmd & 0x4000u) {
            // Joint (80-byte struct -> TrsToMtx1)
            const u32 j = jointArrBase + boneId * 80u;
            const u32 rotOrder = rd32F(M, jointMetaBase + boneId * 84u + 0x50u);
            c.r[3] = 0xE0000008u; c.r[4] = rotOrder; c.r[5] = j + 0x1Cu; c.r[6] = 0xE0000000u;
            hle_EulerToQuatHot(c);
            c.r[3] = 0xE0000018u; c.r[4] = 0xE0000008u; c.r[5] = j + 0x0Cu;
            hle_QuatMulHot(c);
            c.r[3] = 0xE0000028u; c.r[4] = j + 0x28u; c.r[5] = 0xE0000018u;
            hle_QuatMulHot(c);
            wr32F(M, 0xE0000048u, fbits(oneF / bflt(rd32F(M, j + 0x38u))));
            wr32F(M, 0xE000004Cu, fbits(oneF / bflt(rd32F(M, j + 0x3Cu))));
            wr32F(M, 0xE0000050u, fbits(oneF / bflt(rd32F(M, j + 0x40u))));
            c.r[3] = 0xE0000078u; c.r[4] = j + 0x00u; c.r[5] = 0xE0000028u; c.r[6] = 0xE0000048u; c.r[7] = j + 0x44u;
            hle_TrsToMtx1Hot(c);
        } else {
            // Node (100-byte struct -> TrsToMtx2)
            const u32 n = nodeArrBase + boneId * 100u;
            const float p0 = bflt(rd32F(M, n + 0u)),  p1 = bflt(rd32F(M, n + 4u)),  p2 = bflt(rd32F(M, n + 8u));
            const float s0 = bflt(rd32F(M, n + 0x18u)), s1 = bflt(rd32F(M, n + 0x1Cu)), s2 = bflt(rd32F(M, n + 0x20u));
            const float r0 = bflt(rd32F(M, n + 0x24u)), r1 = bflt(rd32F(M, n + 0x28u)), r2 = bflt(rd32F(M, n + 0x2Cu));
            wr32F(M, 0xE0000048u, fbits(-p0));
            wr32F(M, 0xE000004Cu, fbits(-p1));
            wr32F(M, 0xE0000050u, fbits(-p2));
            wr32F(M, 0xE0000054u, fbits((p0 + s0) - r0));
            wr32F(M, 0xE0000058u, fbits((p1 + s1) - r1));
            wr32F(M, 0xE000005Cu, fbits((p2 + s2) - r2));
            const u32 rotOrder = rd32F(M, nodeMetaBase + boneId * 104u + 0x64u);
            c.r[3] = 0xE0000008u; c.r[4] = rotOrder; c.r[5] = n + 0x40u; c.r[6] = 0xE0000000u;
            hle_EulerToQuatHot(c);
            c.r[3] = 0xE0000018u; c.r[4] = 0xE0000008u; c.r[5] = n + 0x30u;
            hle_QuatMulHot(c);
            const float ro0 = bflt(rd32F(M, n + 0x4Cu)), ro1 = bflt(rd32F(M, n + 0x50u)), ro2 = bflt(rd32F(M, n + 0x54u));
            const float t0  = bflt(rd32F(M, n + 0x58u)), t1  = bflt(rd32F(M, n + 0x5Cu)), t2  = bflt(rd32F(M, n + 0x60u));
            wr32F(M, 0xE0000060u, fbits(t0 + (r0 + ro0)));
            wr32F(M, 0xE0000064u, fbits(t1 + (r1 + ro1)));
            wr32F(M, 0xE0000068u, fbits(t2 + (r2 + ro2)));
            c.r[3] = 0xE0000078u; c.r[4] = 0xE0000048u; c.r[5] = n + 0x0Cu;
            c.r[6] = 0xE0000054u; c.r[7] = 0xE0000018u; c.r[8] = 0xE0000060u;
            hle_TrsToMtx2Hot(c);
        }

        const u32 dstMtx = outBase + outIdx * 48u;
        outIdx++;
        if (parentIdx != 0u) {
            c.r[3] = dstMtx;
            c.r[4] = outBase + (parentIdx - 1u) * 48u;
            c.r[5] = 0xE0000078u;
            hle_PSMTXConcat(c);
        } else {
            u8* dstPtr = spineWrite(dstMtx, 48u);
            const u8* srcPtr = spineRead(0xE0000078u, 48u);
            if (dstPtr && srcPtr) [[likely]] {
                memcpy(dstPtr, srcPtr, 48u);
            } else {
                for (u32 k = 0u; k < 48u; k += 4u) wr32F(M, dstMtx + k, rd32F(M, 0xE0000078u + k));
            }
        }
    }

    c.r[1] = savedSp;
    c.lr = savedLr;
}

// ============================================================================
// 6. 0x7FD25E08: Model Render Orchestrator (full native C++/NEON loop)
// ============================================================================
void hle_ModelRenderHot(Ctx& c) {
#if defined(RL_NX_ORACLE)
    oracleProbe(0x7FD25E08u, c);
#endif
    if (g_trace || RT_WATCHING() || g_irqPending) [[unlikely]] {
        f_7FD25E08_orig(c);
        return;
    }
    u8* const M = memBase();
    const u32 inst = c.r[3];
    const u32 mvMtx = c.r[4];
    const u32 isTrans = c.r[5] & 0xFFu;
    u32 flags = c.r[6];
    const u32 arg7 = c.r[7];
    const u32 arg8 = c.r[8];
    const u32 viewSlot = c.r[9];
    const float argf1 = bflt(d2s(c.f[1]));
    const float argf2 = bflt(d2s(c.f[2]));

    const u32 mh = rd32F(M, inst + 0x150u);
    if (!mh) return;
    u32 md = rd32F(M, mh);
    if (!md || rd16F(M, md + 0x26u) == 0u) return;

    const u32 savedSp = c.r[1];
    const u32 savedLr = c.lr;
    // Allocate a 0xB0-byte guest frame for scratch vectors, 3x4 submesh mtx, tint, and stack args to 7FD28AB0.
    // Layout relative to sp = savedSp - 0xB0:
    //   sp+0x08..0x10: stack args for hle_SubmeshBatchDrawHot (flags, arg7, arg8)
    //   sp+0x20..0x23: tint copy for opaque / fade
    //   sp+0x24..0x27: RGB tint source
    //   sp+0x28..0x33: vec3 scratch (bsphere / LOD center)
    //   sp+0x40..0x6F: Mtx34 scratch (submeshMtx)
    const u32 sp = savedSp - 0xB0u;
    c.r[1] = sp;

    // 1. Deferred queue check (when !(flags & 0x80) && viewSlot == 0)
    if (!(flags & 0x80u) && viewSlot == 0u) {
        if (isTrans) {
            c.lr = 0x7FD25ED4u;
            (void)f_7FD24484_reg(c, inst, mvMtx, 1u, flags, arg8, arg7, argf1, argf2);
            c.r[1] = savedSp; c.lr = savedLr;
            return;
        }
        if (rd8F(M, inst + 0x189u) < 0xFFu) {
            if (rd32F(M, md + 0x04u)) {
                c.lr = 0x7FD25F14u;
                (void)f_7FD24484_reg(c, inst, mvMtx, 0u, flags, arg8, arg7, argf1, argf2);
            }
            md = rd32F(M, rd32F(M, inst + 0x150u));
            if (rd32F(M, md + 0x08u)) {
                c.lr = 0x7FD25F50u;
                (void)f_7FD24484_reg(c, inst, mvMtx, 1u, flags, arg8, arg7, argf1, argf2);
            }
            c.r[1] = savedSp; c.lr = savedLr;
            return;
        } else if (rd32F(M, md + 0x08u)) {
            c.lr = 0x7FD25F80u;
            (void)f_7FD24484_reg(c, inst, mvMtx, 1u, flags, arg8, arg7, argf1, argf2);
        }
    }

    md = rd32F(M, rd32F(M, inst + 0x150u));
    const u32 geomList = rd32F(M, md + (isTrans ? 0x08u : 0x04u));
    if (!geomList) {
        c.r[1] = savedSp; c.lr = savedLr;
        return;
    }
    if (rd16F(M, md + 0x20u) == 0u && !(flags & 0x04u)) flags |= 1u;

    if (!(flags & 0x08u)) {
        c.lr = 0x7FD25FD4u;
        (void)f_7FD34A78_reg(c);
        if (!(flags & 0x02u)) {
            c.lr = 0x7FD25FE8u;
            const u32 bs = f_7FD268B4_reg(c, inst);
            c.r[3] = sp + 0x28u; c.r[4] = mvMtx; c.r[5] = bs;
            hle_PSMTXMultVec(c);
            c.r[3] = sp + 0x28u;
            c.f[1] = c.ps1[1] = s2d(rd32F(M, bs + 0x0Cu));
            c.lr = 0x7FD2600Cu;
            f_7FD2F26C(c);
        }
    }

    // 2. Bone-matrix frame-cache check
    const u32 slotOff = viewSlot * 4u;
    const u32 curFrame = rd32S(M, 0x800960FCu);
    u32 mtxBuf;
    if (rd32F(M, inst + slotOff + 0x16Cu) == curFrame) {
        mtxBuf = rd32F(M, inst + slotOff + 0x158u);
        if (!mtxBuf) { c.r[1] = savedSp; c.lr = savedLr; return; }
    } else {
        md = rd32F(M, rd32F(M, inst + 0x150u));
        const u32 stride16 = rd16F(M, inst + 0x180u);
        c.lr = 0x7FD2605Cu;
        mtxBuf = f_7FD27618_reg(c, stride16 * rd16F(M, md + 0x22u));
        wr32F(M, inst + slotOff + 0x158u, mtxBuf);
        if (!mtxBuf) { c.r[1] = savedSp; c.lr = savedLr; return; }
        const u32 invBindBase = rd32F(M, md + 0x00u);
        const u32 boneBase = rd32F(M, inst + 0x14Cu);
        c.lr = 0x7FD2607Cu;
        (void)f_7FD26900_reg(c, mtxBuf, rd8F(M, inst + 0x182u));
        for (u32 sn = md + 0x28u; sn; sn = rd32F(M, sn)) {
            __builtin_prefetch(M + rd32F(M, sn), 0, 3); // RL-NX (Stage167): next bone record (0.055 ms/frame stall)
            const u32 bIdx = rd16F(M, sn + 0x04u);
            if (bIdx == 0u) {
                const u8* srcP = spineRead(mvMtx, 48u);
                u8* dstP = spineWrite(0xE0000000u, 48u);
                if (srcP && dstP) memcpy(dstP, srcP, 48u);
                else for (u32 k = 0u; k < 48u; k += 4u) wr32F(M, 0xE0000000u + k, rd32F(M, mvMtx + k));
            } else {
                c.r[3] = 0xE0000000u; c.r[4] = mvMtx; c.r[5] = boneBase + (bIdx - 1u) * 48u;
                hle_PSMTXConcat(c);
            }
            const u32 ibIdx = rd16F(M, sn + 0x06u);
            if (ibIdx != 0xFFFFu) {
                c.r[3] = 0xE0000030u; c.r[4] = 0xE0000000u; c.r[5] = invBindBase + ibIdx * 48u;
                hle_PSMTXConcat(c);
            }
            const u32 wc = rd16F(M, sn + 0x0Au);
            if (wc) {
                c.r[3] = sn + 0x0Cu; c.r[4] = wc; c.r[5] = boneBase; c.r[6] = invBindBase; c.r[7] = stride16 & 0xFFu;
                c.lr = 0x7FD26130u;
                f_7FD26994(c);
            } else {
                c.r[3] = stride16;
                c.lr = 0x7FD26144u;
                f_7FD27108(c);
            }
        }
        c.lr = 0x7FD26158u;
        f_7FD26938(c);
        wr32F(M, inst + slotOff + 0x16Cu, rd32S(M, 0x800960FCu));
    }

    // 3. GXSetArray for pos/nrm/mtx streams + RGB tint copy
    wr8S(M, sp + 0x24u, rd8F(M, inst + 0x186u));
    wr8S(M, sp + 0x25u, rd8F(M, inst + 0x187u));
    wr8S(M, sp + 0x26u, rd8F(M, inst + 0x188u));
    const u32 stride16 = rd16F(M, inst + 0x180u);
    const u32 stride8 = stride16 & 0xFFu;
    c.r[3] = 0x15u; c.r[4] = mtxBuf;         c.r[5] = stride8; hle_GxArrayNative(c);
    c.r[3] = 0x16u; c.r[4] = mtxBuf + 0x30u; c.r[5] = stride8; hle_GxArrayNative(c);
    c.r[3] = 0x17u; c.r[4] = mtxBuf + 0x54u; c.r[5] = stride8; hle_GxArrayNative(c);

    // Preload LOD constants from SDA2
    const float kFarLod  = bflt(rd32S(M, 0x8009AA90u));
    const float kZeroLod = bflt(rd32S(M, 0x8009AA94u));
    const float kMaxD2   = bflt(rd32S(M, 0x8009AA98u));
    const float kNegOne  = bflt(rd32S(M, 0x8009AA9Cu));
    const float kPosOne  = bflt(rd32S(M, 0x8009AAA0u));
    const float kNearMul = bflt(rd32S(M, 0x8009AAA4u));
    const float kFarMul  = bflt(rd32S(M, 0x8009AAA8u));

    const u32 matTblBase = rd32F(M, inst + 0x144u);
    const u32 boneBase   = rd32F(M, inst + 0x14Cu);
    const u32 lodRoot    = rd32F(M, rd32F(M, inst + 0x150u)); // RL-NX (Stage163): hoist out of submesh loop
    const u32 lodTable   = lodRoot ? rd32F(M, lodRoot + 0x1Cu) : 0u;
    const u32 lodFadeEn  = lodRoot ? rd32F(M, lodRoot + 0x04u) : 0u;
    const u8 instAlpha   = u8(rd8F(M, inst + 0x189u));
    const u32 tintWord   = rd32S(M, sp + 0x24u);
    // RL-NX (Stage163/164): Hoist mvMtx 3x4 floats + frustum view (0x7FE05C54) once per model
    // so every submesh runs an inline NEON sphere+OBB cull without per-submesh f_7FD2934C/runDirect/nativeSpan.
    alignas(16) float mvF[12];
    const u8* const mvPtr = spineRead(mvMtx, 48u);
    bool mvFinite = false;
#if defined(__aarch64__) || defined(RL_NX_PC_NEON)
    float32x4_t mvCx{}, mvCy{}, mvCz{}, mvCt{};
    if (mvPtr) [[likely]] {
        const uint8x16_t raw0 = vld1q_u8(mvPtr + 0);
        const uint8x16_t raw1 = vld1q_u8(mvPtr + 16);
        const uint8x16_t raw2 = vld1q_u8(mvPtr + 32);
        const uint32x4_t r0u = vreinterpretq_u32_u8(vrev32q_u8(raw0));
        const uint32x4_t r1u = vreinterpretq_u32_u8(vrev32q_u8(raw1));
        const uint32x4_t r2u = vreinterpretq_u32_u8(vrev32q_u8(raw2));
        const uint32x4_t expMask = vdupq_n_u32(0x7F800000u);
        const uint32x4_t bad = vorrq_u32(vceqq_u32(vandq_u32(r0u, expMask), expMask),
                               vorrq_u32(vceqq_u32(vandq_u32(r1u, expMask), expMask),
                                         vceqq_u32(vandq_u32(r2u, expMask), expMask)));
        mvFinite = (vmaxvq_u32(bad) == 0u);
        const float32x4_t r0 = vreinterpretq_f32_u32(r0u);
        const float32x4_t r1 = vreinterpretq_f32_u32(r1u);
        const float32x4_t r2 = vreinterpretq_f32_u32(r2u);
        vst1q_f32(mvF + 0, r0);
        vst1q_f32(mvF + 4, r1);
        vst1q_f32(mvF + 8, r2);
        if (mvFinite) {
            const float32x4_t zero = vdupq_n_f32(0.0f);
            const float32x4x2_t t01 = vtrnq_f32(r0, r1);
            const float32x4x2_t t23 = vtrnq_f32(r2, zero);
            mvCx = vcombine_f32(vget_low_f32(t01.val[0]), vget_low_f32(t23.val[0]));
            mvCy = vcombine_f32(vget_low_f32(t01.val[1]), vget_low_f32(t23.val[1]));
            mvCz = vcombine_f32(vget_high_f32(t01.val[0]), vget_high_f32(t23.val[0]));
            mvCt = vcombine_f32(vget_high_f32(t01.val[1]), vget_high_f32(t23.val[1]));
        }
    } else
#endif
    {
        for (u32 mi = 0; mi < 12u; ++mi) mvF[mi] = bflt(rd32F(M, mvMtx + mi * 4u));
    }

    bool cullHoisted = false;
#if defined(__aarch64__) || defined(RL_NX_PC_NEON)
    float32x4_t frPa{}, frPb{}, frPc{}, frPd{};
    float frNearZ = 0.0f, frScale = 0.0f;
    if (!(flags & 0x41u) && !g_trace && !RT_WATCHING() && c.gqr[0] == 0u && !g_oracleIo) [[likely]] {
        const u8* const vPtr = spineRead(0x7FE05C54u, 112u);
        if (vPtr) [[likely]] {
            const uint32x4_t expMask = vdupq_n_u32(0x7F800000u);
            uint32x4_t vBad = vdupq_n_u32(0u);
            alignas(16) float pl[4][4];
            for (unsigned i = 0; i < 4; ++i) {
                const uint32x4_t ru = vreinterpretq_u32_u8(vrev32q_u8(vld1q_u8(vPtr + 32u + 16u * i)));
                vBad = vorrq_u32(vBad, vceqq_u32(vandq_u32(ru, expMask), expMask));
                vst1q_f32(pl[i], vreinterpretq_f32_u32(ru));
            }
            const uint32x4_t ru4 = vreinterpretq_u32_u8(vrev32q_u8(vld1q_u8(vPtr + 96u)));
            vBad = vorrq_u32(vBad, vceqq_u32(vandq_u32(ru4, expMask), expMask));
            const u32 scBits = ld32be(arenaPtrM(M, 0x8009AAD8u));
            if (vmaxvq_u32(vBad) == 0u && (scBits & 0x7F800000u) != 0x7F800000u) [[likely]] {
                const float32x4x4_t planes = vld4q_f32(&pl[0][0]);
                frPa = planes.val[0]; frPb = planes.val[1]; frPc = planes.val[2]; frPd = planes.val[3];
                frNearZ = bflt(ld32be(vPtr + 100u));
                frScale = bflt(scBits);
                cullHoisted = true;
            }
        }
    }
#endif
    auto submeshVisible = [&](u32 desc, u32 smMtx, bool isMv, u32 lr) -> bool {
#if defined(__aarch64__) || defined(RL_NX_PC_NEON)
        if (cullHoisted && !g_irqPending) [[likely]] {
            const u8* const bAddrPtr = spineRead(desc + 32u, 4u);
            if (bAddrPtr) [[likely]] {
                const u32 bAddr = ld32be(bAddrPtr);
                if (!bAddr) return true; // null bounds => always visible (matches objectCull)
                const u8* const bnd = spineRead(bAddr, 64u);
                const u8* const mPtr = isMv ? mvPtr : spineRead(smMtx, 48u);
                if (bnd && mPtr && (!isMv || mvFinite)) [[likely]] {
                const uint32x4_t expMask = vdupq_n_u32(0x7F800000u);
                const uint32x4_t b0u = vreinterpretq_u32_u8(vrev32q_u8(vld1q_u8(bnd)));
                if (vmaxvq_u32(vceqq_u32(vandq_u32(b0u, expMask), expMask)) == 0u) [[likely]] {
                    float32x4_t cx, cy, cz, ct;
                    float m00, m10, m20;
                    bool mOk = true;
                    if (isMv) {
                        cx = mvCx; cy = mvCy; cz = mvCz; ct = mvCt;
                        m00 = mvF[0]; m10 = mvF[4]; m20 = mvF[8];
                    } else {
                        const uint32x4_t r0u = vreinterpretq_u32_u8(vrev32q_u8(vld1q_u8(mPtr + 0)));
                        const uint32x4_t r1u = vreinterpretq_u32_u8(vrev32q_u8(vld1q_u8(mPtr + 16)));
                        const uint32x4_t r2u = vreinterpretq_u32_u8(vrev32q_u8(vld1q_u8(mPtr + 32)));
                        const uint32x4_t bad = vorrq_u32(vceqq_u32(vandq_u32(r0u, expMask), expMask),
                                               vorrq_u32(vceqq_u32(vandq_u32(r1u, expMask), expMask),
                                                         vceqq_u32(vandq_u32(r2u, expMask), expMask)));
                        mOk = (vmaxvq_u32(bad) == 0u);
                        if (mOk) {
                            const float32x4_t r0 = vreinterpretq_f32_u32(r0u);
                            const float32x4_t r1 = vreinterpretq_f32_u32(r1u);
                            const float32x4_t r2 = vreinterpretq_f32_u32(r2u);
                            m00 = vgetq_lane_f32(r0, 0); m10 = vgetq_lane_f32(r1, 0); m20 = vgetq_lane_f32(r2, 0);
                            const float32x4_t zero = vdupq_n_f32(0.0f);
                            const float32x4x2_t t01 = vtrnq_f32(r0, r1);
                            const float32x4x2_t t23 = vtrnq_f32(r2, zero);
                            cx = vcombine_f32(vget_low_f32(t01.val[0]), vget_low_f32(t23.val[0]));
                            cy = vcombine_f32(vget_low_f32(t01.val[1]), vget_low_f32(t23.val[1]));
                            cz = vcombine_f32(vget_high_f32(t01.val[0]), vget_high_f32(t23.val[0]));
                            ct = vcombine_f32(vget_high_f32(t01.val[1]), vget_high_f32(t23.val[1]));
                        }
                    }
                    if (mOk) [[likely]] {
                        const float32x4_t bv0 = vreinterpretq_f32_u32(b0u);
                        const float32x4_t sPos = vaddq_f32(
                            vfmaq_laneq_f32(vmulq_laneq_f32(cx, bv0, 0), cz, bv0, 2),
                            vaddq_f32(vmulq_laneq_f32(cy, bv0, 1), ct));
                        const float sx = vgetq_lane_f32(sPos, 0);
                        const float sy = vgetq_lane_f32(sPos, 1);
                        const float sz = vgetq_lane_f32(sPos, 2);
                        const float radius = vgetq_lane_f32(bv0, 3);
                        const float rx = float(double(radius) * double(m00));
                        const float ry = float(double(radius) * double(m10));
                        const float rz = float(double(radius) * double(m20));
                        double squared = rsingle(double(rx) * double(rx));
                        squared = rsingle(fma_(ry, ry, squared));
                        squared = rsingle(fma_(rz, rz, squared));
                        if (std::isfinite(sx) && std::isfinite(sy) && std::isfinite(sz) &&
                            squared > 0.0 && std::isfinite(squared)) [[likely]] {
                            const float sphereRadius = float(double(frScale) * fres(frsqrte(squared)));
                            if (std::isfinite(sphereRadius)) [[likely]] {
                                if (sz < frNearZ) return false;
                                const float32x4_t sDist = vaddq_f32(vaddq_f32(vmulq_n_f32(frPa, sx), vmulq_n_f32(frPb, sy)), vmulq_n_f32(frPc, sz));
                                const float32x4_t sEdge = vsubq_f32(frPd, vdupq_n_f32(sphereRadius));
                                if (vmaxvq_u32(vcltq_f32(sDist, sEdge)) != 0u) return false;
                                // Sphere accepted: check OBB (bounds+16..+64 = 12 floats: center + 3 axes).
                                const uint32x4_t o0u = vreinterpretq_u32_u8(vrev32q_u8(vld1q_u8(bnd + 16)));
                                const uint32x4_t o1u = vreinterpretq_u32_u8(vrev32q_u8(vld1q_u8(bnd + 32)));
                                const uint32x4_t o2u = vreinterpretq_u32_u8(vrev32q_u8(vld1q_u8(bnd + 48)));
                                const uint32x4_t oBad = vorrq_u32(vceqq_u32(vandq_u32(o0u, expMask), expMask),
                                                        vorrq_u32(vceqq_u32(vandq_u32(o1u, expMask), expMask),
                                                                  vceqq_u32(vandq_u32(o2u, expMask), expMask)));
                                if (vmaxvq_u32(oBad) == 0u) [[likely]] {
                                    alignas(16) float ob[12];
                                    vst1q_f32(ob + 0, vreinterpretq_f32_u32(o0u));
                                    vst1q_f32(ob + 4, vreinterpretq_f32_u32(o1u));
                                    vst1q_f32(ob + 8, vreinterpretq_f32_u32(o2u));
                                    const float32x4_t bPos = vaddq_f32(
                                        vfmaq_n_f32(vmulq_n_f32(cx, ob[0]), cz, ob[2]),
                                        vaddq_f32(vmulq_n_f32(cy, ob[1]), ct));
                                    const float32x4_t ax0 = vaddq_f32(vfmaq_n_f32(vmulq_n_f32(cx, ob[3]), cz, ob[5]), vmulq_n_f32(cy, ob[4]));
                                    const float32x4_t ax1 = vaddq_f32(vfmaq_n_f32(vmulq_n_f32(cx, ob[6]), cz, ob[8]), vmulq_n_f32(cy, ob[7]));
                                    const float32x4_t ax2 = vaddq_f32(vfmaq_n_f32(vmulq_n_f32(cx, ob[9]), cz, ob[11]), vmulq_n_f32(cy, ob[10]));
                                    const float bx = vgetq_lane_f32(bPos, 0), by = vgetq_lane_f32(bPos, 1), bz = vgetq_lane_f32(bPos, 2);
                                    const uint32x4_t axBad = vorrq_u32(
                                        vceqq_u32(vandq_u32(vreinterpretq_u32_f32(ax0), expMask), expMask),
                                        vorrq_u32(vceqq_u32(vandq_u32(vreinterpretq_u32_f32(ax1), expMask), expMask),
                                                  vceqq_u32(vandq_u32(vreinterpretq_u32_f32(ax2), expMask), expMask)));
                                    // Lane 3 of ax0..ax2 is 0.0f (finite), so vmaxvq_u32 checks all 3 xyz lanes.
                                    if (std::isfinite(bx) && std::isfinite(by) && std::isfinite(bz) && vmaxvq_u32(axBad) == 0u) [[likely]] {
                                        if (bz < frNearZ) return false;
                                        const float32x4_t p0 = vabsq_f32(vaddq_f32(vaddq_f32(vmulq_laneq_f32(frPa, ax0, 0), vmulq_laneq_f32(frPb, ax0, 1)), vmulq_laneq_f32(frPc, ax0, 2)));
                                        const float32x4_t p1 = vabsq_f32(vaddq_f32(vaddq_f32(vmulq_laneq_f32(frPa, ax1, 0), vmulq_laneq_f32(frPb, ax1, 1)), vmulq_laneq_f32(frPc, ax1, 2)));
                                        const float32x4_t p2 = vabsq_f32(vaddq_f32(vaddq_f32(vmulq_laneq_f32(frPa, ax2, 0), vmulq_laneq_f32(frPb, ax2, 1)), vmulq_laneq_f32(frPc, ax2, 2)));
                                        const float32x4_t rad = vaddq_f32(vaddq_f32(p0, p1), p2);
                                        const float32x4_t ctr = vaddq_f32(vaddq_f32(vmulq_n_f32(frPa, bx), vmulq_n_f32(frPb, by)), vmulq_n_f32(frPc, bz));
                                        return vmaxvq_u32(vcltq_f32(ctr, vsubq_f32(frPd, rad))) == 0u;
                                    }
                                }
                            }
                        }
                    }
                }
            }
            }
        }
#endif
        c.r[3] = 0x7FE05C54u; c.r[4] = desc; c.r[5] = smMtx; c.lr = lr;
        f_7FD2934C(c);
        return (c.r[3] & 0xFFu) != 0u;
    };
    auto putOpq = [](u32 addr, u32 smVal, u8 aVal) {
        if ((addr - 0xE0000000u) <= 0x3FFBu) [[likely]] { // RL-NX (Stage163): exact 5-byte bounds check in 16 KiB locked cache
            u8* lc = g_lockedCache + (addr & 0x3FFFu);
            st32be(lc, smVal);
            lc[4] = aVal;
        } else {
            u8* const m = memBase();
            wr32F(m, addr, smVal);
            wr8F(m, addr + 4u, aVal);
        }
    };

    // Pre-write stack args for hle_SubmeshBatchDrawHot once (constant across all batches!)
    wr32S(M, sp + 0x08u, flags);
    wr32S(M, sp + 0x0Cu, arg7);
    wr32S(M, sp + 0x10u, arg8);

    u32 fadeBatchPtr = 0x7FE05418u;
    u32 fadeBatchCount = 0u;
    u32 fadeEntryOff = 0u;
    bool anyLodFade = false;
    bool queuedFadePass = false;

    // 4. Geometry / MaterialGroup / Submesh walk
    for (u32 g = geomList; g; g = rd32F(M, g)) {
        bool needGeomSetup = true;
        for (u32 mg = rd32F(M, g + 0x04u); mg; mg = rd32F(M, mg)) {
            u32 opqCount = 0u;
            u32 opqPtr = 0xE0002074u;
            if (flags & 1u) {
                for (u32 sm = rd32F(M, mg + 0x08u); sm; sm = rd32F(M, sm)) {
                    putOpq(opqPtr, sm, instAlpha); // RL-NX (Stage163): direct locked-cache store
                    opqPtr += 8u;
                    opqCount++;
                }
                anyLodFade = false;
            } else {
                const u32 batchEntriesBase = 0x7FE04418u + fadeEntryOff;
                u32 batchFadeCount = 0u;
                wr32F(M, fadeBatchPtr + 0x00u, g);
                wr32F(M, fadeBatchPtr + 0x04u, mg);
                wr32F(M, fadeBatchPtr + 0x08u, batchEntriesBase);
                wr32F(M, fadeBatchPtr + 0x0Cu, 0u);
                for (u32 sm = rd32F(M, mg + 0x08u); sm; sm = rd32F(M, sm)) {
                    // RL-NX (Stage167): hints only. Descriptor and bone matrix now, next submesh node early.
                    __builtin_prefetch(M + rd32F(M, sm), 0, 3);
                    __builtin_prefetch(M + rd32F(M, sm + 0x04u), 0, 3);
                    const u32 bIdx = rd16F(M, sm + 0x0Au);
                    if (bIdx) __builtin_prefetch(M + boneBase + (bIdx - 1u) * 48u, 0, 3);
                    u32 smMtx = mvMtx;
                    if (bIdx) {
                        c.r[3] = sp + 0x40u; c.r[4] = mvMtx; c.r[5] = boneBase + (bIdx - 1u) * 48u;
                        hle_PSMTXConcat(c);
                        smMtx = sp + 0x40u;
                    }
                    const u32 desc = rd32F(M, sm + 0x04u);
                    const u32 lodIdx = rd16F(M, desc + 0x02u);
                    u8 alpha;
                    if (lodIdx == 0xFFFFu) {
                        if (flags & 0x400u) continue;
                        if (!(flags & 0x40u)) {
                            if (!submeshVisible(desc, smMtx, bIdx == 0u, 0x7FD262ACu)) continue;
                        }
                        alpha = instAlpha;
                    } else {
                        const u32 lg = lodTable + lodIdx * 20u;
                        const u32 lb = rd16F(M, lg + 0x02u);
                        float lx = 0.0f, ly = 0.0f, lz = 0.0f;
                        if (lb) {
                            c.lr = 0x7FD2630Cu;
                            (void)f_7FC8FA44_reg(c, sp + 0x28u, mvMtx, boneBase + (lb - 1u) * 48u, lg + 0x04u);
                            if (!(flags & 0x230u)) {
                                lx = bflt(rd32S(M, sp + 0x28u));
                                ly = bflt(rd32S(M, sp + 0x2Cu));
                                lz = bflt(rd32S(M, sp + 0x30u));
                            }
                        } else {
                            // RL-NX (Stage163): Inline 3x4 PSMTXMultVec skips HLE call + guest stack round-trip.
                            const float vx = bflt(rd32F(M, lg + 0x04u));
                            const float vy = bflt(rd32F(M, lg + 0x08u));
                            const float vz = bflt(rd32F(M, lg + 0x0Cu));
                            lx = (mvF[0] * vx + mvF[1] * vy) + (mvF[2] * vz + mvF[3]);
                            ly = (mvF[4] * vx + mvF[5] * vy) + (mvF[6] * vz + mvF[7]);
                            lz = (mvF[8] * vx + mvF[9] * vy) + (mvF[10] * vz + mvF[11]);
                        }
                        float distSq;
                        if (flags & 0x010u) distSq = kFarLod;
                        else if (flags & 0x020u) distSq = kZeroLod;
                        else if (flags & 0x200u) {
                            const float b = bflt(rd32F(M, inst + 0x154u));
                            const float bb = b * b;
                            distSq = (bb < kMaxD2) ? bb : kMaxD2;
                        } else {
                            const float d2 = std::fmaf(lz, lz, lx * lx) + ly * ly;
                            const float bias = bflt(rd32F(M, inst + 0x154u));
                            const float sgn = (bias < kZeroLod) ? kNegOne : kPosOne;
                            float v = d2 + bias * (bias * sgn);
                            if (v < kZeroLod) v = kZeroLod;
                            if (v > kMaxD2) v = kMaxD2;
                            distSq = v;
                        }
                        const u32 minI = rd8F(M, desc + 0x07u);
                        const u32 maxI = rd8F(M, desc + 0x08u);
                        const u32 dt = rd32F(M, lg + 0x10u);
                        const float minD = minI ? bflt(rd32F(M, dt + (minI - 1u) * 4u)) : kZeroLod;
                        const float maxD = (maxI != 255u) ? bflt(rd32F(M, dt + (maxI - 1u) * 4u)) : kFarLod;
                        const float nearStart = kNearMul * minD;
                        const float farEnd    = kFarMul * maxD;
                        if (distSq < nearStart * nearStart || distSq > farEnd * farEnd) continue;
                        if (!(flags & 0x40u)) {
                            if (!submeshVisible(desc, smMtx, bIdx == 0u, 0x7FD26480u)) continue;
                        }
                        const float dist = std::sqrt(distSq);
                        if ((dist < minD || dist > maxD) && !isTrans &&
                            lodFadeEn &&
                            !(flags & 0x80u) && viewSlot == 0u) {
                            if (!queuedFadePass) {
                                c.lr = 0x7FD26500u;
                                (void)f_7FD24484_reg(c, inst, mvMtx, 0u, flags | 0x400u, arg8, arg7, argf1, argf2);
                                queuedFadePass = true;
                            }
                            continue;
                        }
                        if (dist < minD) {
                            float t = (dist - nearStart) / (minD - nearStart);
                            if (t < kZeroLod) t = kZeroLod;
                            if (t > kPosOne) t = kPosOne;
                            anyLodFade = true;
                            alpha = u8(s32(float(instAlpha) * t));
                        } else if (dist > maxD) {
                            float t = (farEnd - dist) / (farEnd - maxD);
                            if (t < kZeroLod) t = kZeroLod;
                            if (t > kPosOne) t = kPosOne;
                            anyLodFade = true;
                            alpha = u8(s32(float(instAlpha) * t));
                        } else {
                            if (flags & 0x400u) continue;
                            alpha = instAlpha;
                        }
                    }
                    if (alpha == 0xFFu) {
                        putOpq(opqPtr, sm, 0xFFu); // RL-NX (Stage163): direct locked-cache store
                        opqPtr += 8u;
                        opqCount++;
                    } else {
                        wr32F(M, batchEntriesBase + batchFadeCount * 8u, sm);
                        wr8F(M, batchEntriesBase + batchFadeCount * 8u + 4u, alpha);
                        batchFadeCount++;
                        fadeEntryOff += 8u;
                    }
                }
                if (batchFadeCount != 0u) {
                    wr32F(M, fadeBatchPtr + 0x0Cu, batchFadeCount);
                    fadeBatchPtr += 0x10u;
                    fadeBatchCount++;
                }
            }

            if (opqCount != 0u) {
                if (needGeomSetup) {
                    c.r[3] = 0x7FE05C18u; c.r[4] = g; c.lr = 0x7FD2670Cu;
                    f_7FD28640(c);
                    needGeomSetup = false;
                }
                wr32S(M, sp + 0x20u, tintWord);
                const u32 matPtr = matTblBase + rd16F(M, mg + 0x04u) * 272u + 8u;
                c.r[3] = 0x7FE05C18u; c.r[4] = 0xE0002074u; c.r[5] = opqCount;
                c.r[6] = sp + 0x20u;  c.r[7] = matPtr;      c.r[8] = 1u;
                c.r[9] = mtxBuf + 0x30u; c.r[10] = stride16;
                c.f[1] = c.ps1[1] = s2d(fbits(argf2));
                c.lr = 0x7FD2675Cu;
                hle_SubmeshBatchDrawHot(c);
            }
        }
    }

    // 5. Alpha-fade pass
    if (fadeBatchCount != 0u) {
        const bool toggleBlend = (anyLodFade && instAlpha == 0xFFu);
        if (toggleBlend) {
            const u32 gxSt = rd32S(M, 0x80096200u);
            c.lr = 0x7FD26798u; f_7FD34414_reg(c, gxSt, 1u);
            c.lr = 0x7FD267A8u; (void)f_7FD33D10_reg(c, rd32S(M, 0x80096200u), 1u);
        }
        u32 curG = 0u;
        for (u32 i = 0u, bp = 0x7FE05418u; i < fadeBatchCount; ++i, bp += 0x10u) {
            const u32 bg = rd32F(M, bp + 0x00u);
            if (bg != curG) {
                curG = bg;
                c.r[3] = 0x7FE05C18u; c.r[4] = bg; c.lr = 0x7FD267E4u;
                f_7FD28640(c);
            }
            wr32S(M, sp + 0x20u, tintWord);
            const u32 mg = rd32F(M, bp + 0x04u);
            const u32 matPtr = matTblBase + rd16F(M, mg + 0x04u) * 272u + 8u;
            c.r[3] = 0x7FE05C18u; c.r[4] = rd32F(M, bp + 0x08u); c.r[5] = rd32F(M, bp + 0x0Cu);
            c.r[6] = sp + 0x20u;  c.r[7] = matPtr;               c.r[8] = 1u;
            c.r[9] = mtxBuf + 0x30u; c.r[10] = stride16;
            c.f[1] = c.ps1[1] = s2d(fbits(argf2));
            c.lr = 0x7FD26830u;
            hle_SubmeshBatchDrawHot(c);
        }
        if (toggleBlend) {
            const u32 gxSt = rd32S(M, 0x80096200u);
            c.lr = 0x7FD2685Cu; f_7FD34414_reg(c, gxSt, 0u);
            c.lr = 0x7FD2686Cu; (void)f_7FD33D10_reg(c, rd32S(M, 0x80096200u), 3u);
        }
    }

    c.r[1] = savedSp;
    c.lr = savedLr;
}

// ============================================================================
// 7. 0x7FCB34EC: Terrain Height + Normal Query (Stage165)
// ============================================================================
static inline s32 sampleTerrainHeight165(u8* M, u32 terrain, s32 gx, s32 gz) noexcept {
    s32 tx = gx >> 3;
    s32 tz = gz >> 3;
    u32 flagX = 0u, flagZ = 0u, flags;
    if (tx >= -128 && tx < 352 && tz >= -128 && tz < 352) {
        flagX = rd8V(M, terrain + u32(tx) + 0x1B8u);
        flagZ = rd8V(M, terrain + u32(tz) + 0x318u);
        flags = flagX | flagZ;
    } else {
        flags = 0x80u;
    }
    if (flags == 0u) {
        const s32 offZ = s32(u32(rd16V(M, terrain + 0x3Au)) << 3);
        const s32 offX = s32(u32(rd16V(M, terrain + 0x38u)) << 3);
        const s32 stride = s32(rd16V(M, terrain + 0x30u));
        const u32 base = rd32V(M, terrain + 0x90u);
        const u32 idx = u32(gx - offX) + u32(stride * (gz - offZ));
        return s32(s8(rd8V(M, base + idx)));
    }
    if (flags & 0x80u) {
        const s32 w = s32(rd16V(M, terrain + 0x34u));
        const s32 h = s32(rd16V(M, terrain + 0x36u));
        const s32 maxGx = w << 3;
        const s32 maxGz = h << 3;
        gx = (gx < 0) ? 0 : (gx > maxGx ? maxGx : gx);
        gz = (gz < 0) ? 0 : (gz > maxGz ? maxGz : gz);
        tx = (tx < 0) ? 0 : (tx > (w - 1) ? (w - 1) : tx);
        tz = (tz < 0) ? 0 : (tz > (h - 1) ? (h - 1) : tz);
        if (tx >= -128 && tx < 352 && tz >= -128 && tz < 352) {
            flagX = rd8V(M, terrain + u32(tx) + 0x1B8u);
            flagZ = rd8V(M, terrain + u32(tz) + 0x318u);
            flags = flagX | flagZ;
        } else {
            flags = 0x80u;
        }
        if (flags & 0x80u) return -128;
        if (flags == 0u) {
            const s32 offZ = s32(u32(rd16V(M, terrain + 0x3Au)) << 3);
            const s32 offX = s32(u32(rd16V(M, terrain + 0x38u)) << 3);
            const s32 stride = s32(rd16V(M, terrain + 0x30u));
            const u32 base = rd32V(M, terrain + 0x90u);
            const u32 idx = u32(gx - offX) + u32(stride * (gz - offZ));
            return s32(s8(rd8V(M, base + idx)));
        }
    }
    const u32 lodByte = (s32(flagX) > s32(flagZ)) ? flagX : flagZ;
    const s32 level = s32(lodByte) >> 5;
    const u32 blk = terrain + u32(level * 40) + 0x94u;
    const u32 sub = (lodByte >> 3) & 3u;
    const s32 ox = s32(rd8V(M, blk + sub)) << 3;
    const s32 oz = s32(rd8V(M, blk + sub + 4u)) << 3;
    const u32 stride = rd16V(M, blk + (sub << 1) + 8u);
    const u32 base = rd32V(M, blk + (sub << 2) + 0x18u);
    const u32 sh = u32(level + 1);
    const u32 mask = (1u << sh) - 1u;
    const s32 lx = gx - ox;
    const s32 lz = gz - oz;
    const u32 ptr = base + u32(s32(stride) * (lz >> sh)) + u32(lx >> sh);
    const u32 invSh = u32(7 - level);
    const s32 fx = s32((u32(lx) & mask) << invSh);
    const s32 fz = s32((u32(lz) & mask) << invSh);
    const s32 fzM = fz - 256;
    s32 h01, dx, dz;
    if (fx + fzM > 0) {
        h01 = s32(s8(rd8V(M, ptr + stride)));
        const s32 h11 = s32(s8(rd8V(M, ptr + stride + 1u)));
        const s32 h10 = s32(s8(rd8V(M, ptr + 1u)));
        dx = h01 - h11;
        dz = h10 - h11;
    } else {
        const s32 h00 = s32(s8(rd8V(M, ptr)));
        h01 = s32(s8(rd8V(M, ptr + stride)));
        const s32 h10 = s32(s8(rd8V(M, ptr + 1u)));
        dx = h00 - h10;
        dz = h00 - h01;
    }
    return h01 - (((dx * fx) + (dz * fzM)) >> 8);
}

void hle_TerrainHeightQueryHot(Ctx& c) {
#if defined(RL_NX_ORACLE)
    oracleProbe(0x7FCB34ECu, c);
#endif
    if (g_trace || RT_WATCHING()) [[unlikely]] {
        f_7FCB34EC_orig(c);
        return;
    }
    u8* const M = memBase();
    const u32 outHeightPtr = c.r[3];
    const u32 outNormalPtr = c.r[4];
    if (rd32V(M, 0x7FDF5E60u) == 0u) {
        c.r[3] = 0u;
        return;
    }
    const u32 terrain = rd32V(M, 0x7FDF5E64u);
    const float sx0 = bflt(d2s(c.f[1]));
    const float sy0 = bflt(rd32S(M, 0x80099010u));
    const float sz0 = bflt(d2s(c.f[2]));
    // Inline PSMTXMultVec(mtx = terrain + 0x48, src = (sx0, sy0, sz0)):
    const u32 mAddr = terrain + 0x48u;
    const float m00 = bflt(rd32V(M, mAddr + 0x00u)), m01 = bflt(rd32V(M, mAddr + 0x04u)),
                m02 = bflt(rd32V(M, mAddr + 0x08u)), m03 = bflt(rd32V(M, mAddr + 0x0Cu));
    const float m20 = bflt(rd32V(M, mAddr + 0x20u)), m21 = bflt(rd32V(M, mAddr + 0x24u)),
                m22 = bflt(rd32V(M, mAddr + 0x28u)), m23 = bflt(rd32V(M, mAddr + 0x2Cu));
    const float lx = fmaF(sz0, m02, sx0 * m00) + fmaF(1.0f, m03, sy0 * m01);
    const float lz = fmaF(sz0, m22, sx0 * m20) + fmaF(1.0f, m23, sy0 * m21);

    const float invStep = bflt(rd32S(M, 0x8009901Cu));
    const float fzScaled = rsingle(double(invStep) * double(lz));
    const float fxScaled = rsingle(double(invStep) * double(lx));
    const s32 iz = s32(fctiwz_(double(fzScaled)));
    const s32 ix = s32(fctiwz_(double(fxScaled)));
    const float u = rsingle(double(fxScaled) - double(ix));
    const float v = rsingle(double(fzScaled) - double(iz + 1));

    const float h10 = float(sampleTerrainHeight165(M, terrain, ix + 1, iz));
    const float h01 = float(sampleTerrainHeight165(M, terrain, ix, iz + 1));
    float dhx, dhz;
    if (rsingle(double(u) + double(v)) < sy0) {
        const float h00 = float(sampleTerrainHeight165(M, terrain, ix, iz));
        dhx = rsingle(double(h00) - double(h10));
        dhz = rsingle(double(h00) - double(h01));
    } else {
        const float h11 = float(sampleTerrainHeight165(M, terrain, ix + 1, iz + 1));
        dhx = rsingle(double(h01) - double(h11));
        dhz = rsingle(double(h10) - double(h11));
    }
    const float termX = rsingle(double(dhx) * double(u));
    const float termZ = rsingle(double(dhz) * double(v));
    const float hInterp = rsingle(double(h01) - double(rsingle(double(termX) + double(termZ))));
    const float scaleY = bflt(rd32V(M, terrain + 0x28u));
    const float baseY = bflt(rd32V(M, terrain + 0x04u));
    const float finalH = rsingle(double(baseY) + double(rsingle(double(hInterp) * double(scaleY))));
    wr32V(M, outHeightPtr, fbits(finalH));

    if (outNormalPtr != 0u) {
        const float sx = bflt(rd32V(M, terrain + 0x24u));
        const float sz = bflt(rd32V(M, terrain + 0x2Cu));
        const float nx = rsingle(double(dhx) * double(rsingle(double(scaleY) * double(sz))));
        const float ny = rsingle(double(sx) * double(sz));
        const float nz = rsingle(double(dhz) * double(rsingle(double(sx) * double(scaleY))));
        wr32V(M, outNormalPtr + 0u, fbits(nx));
        wr32V(M, outNormalPtr + 4u, fbits(ny));
        wr32V(M, outNormalPtr + 8u, fbits(nz));
        const u32 savedLr = c.lr;
        const u32 savedSp = c.r[1];
        const u32 sp = savedSp - 0x20u;
        wr32S(M, sp, savedSp);
        c.r[1] = sp;
        c.r[3] = outNormalPtr;
        c.lr = 0x7FCB4268u;
        f_7FC90D50(c);
        c.r[1] = savedSp;
        c.lr = savedLr;
    }
    c.r[3] = 1u;
}

// ============================================================================
// 8. 0x7FCA8114: Collision Swept-Sphere / Box Test (Stage165)
// ============================================================================
void hle_CollisionBoxSweepHot(Ctx& c) {
#if defined(RL_NX_ORACLE)
    // RL-NX (Stage167): R2_ORACLE_DEEP=1 probes only calls that pass the slab test below (nothing written by then), so
    // the hit path is compared too; at the entry nearly every sampled call is an early miss.
    static const bool deep = getenv("R2_ORACLE_DEEP") != nullptr;
    if (!deep) oracleProbe(0x7FCA8114u, c);
#endif
    if (g_trace || RT_WATCHING()) [[unlikely]] {
        f_7FCA8114_orig(c);
        return;
    }
    u8* const M = memBase();
    const u32 rayOrigin = c.r[3];
    const u32 rayDir = c.r[4];
    const u32 boxMin = c.r[5];
    const u32 boxMax = c.r[6];
    const u32 hitOut = c.r[7];
    const float rayLen = bflt(d2s(c.f[1]));
    const float radius = bflt(d2s(c.f[2]));

    const float zeroF = bflt(rd32S(M, 0x80098FE4u));
    const float oneF  = bflt(rd32S(M, 0x80098FECu));
    const float halfF = bflt(rd32S(M, 0x80098FF0u));
    const float negOneF = bflt(rd32S(M, 0x80098FF4u));

    float dir[3], sdir[3], bmin[3], bmax[3], sz[3], ctr[3], hext[3], rel[3], orig[3];
    for (int i = 0; i < 3; ++i) {
        const u32 off = u32(i * 4);
        orig[i] = bflt(rd32F(M, rayOrigin + off));
        dir[i]  = bflt(rd32F(M, rayDir + off));
        bmin[i] = bflt(rd32F(M, boxMin + off));
        bmax[i] = bflt(rd32F(M, boxMax + off));
        sdir[i] = dir[i] * rayLen;
        sz[i]   = bmax[i] - bmin[i];
        ctr[i]  = fmaF(sz[i], halfF, bmin[i]);
        hext[i] = halfF * sz[i];
        rel[i]  = orig[i] - ctr[i];
    }

    float tMin = zeroF;
    float tMax = oneF;
    s32 hitAxis = 0;
    for (int i = 0; i < 3; ++i) {
        const float ext = radius + hext[i];
        const float d = sdir[i];
        const float p = rel[i];
        if (d == zeroF) {
            if (!(p <= ext && p >= fneg_(ext))) {
                c.r[3] = 0u;
                return;
            }
        } else {
            const float tPos = (ext - p) / d;
            if (d < zeroF) {
                if (tPos > tMax) { c.r[3] = 0u; return; }
                if (tPos > tMin) { tMin = tPos; hitAxis = i + 1; }
                const float tNeg = (fneg_(ext) - p) / d;
                if (tNeg < tMin) { c.r[3] = 0u; return; }
                if (tNeg < tMax) tMax = tNeg;
            } else {
                if (tPos < tMin) { c.r[3] = 0u; return; }
                if (tPos < tMax) tMax = tPos;
                const float tNeg = (fneg_(ext) - p) / d;
                if (tNeg > tMax) { c.r[3] = 0u; return; }
                if (tNeg > tMin) { tMin = tNeg; hitAxis = -(i + 1); }
            }
        }
    }

#if defined(RL_NX_ORACLE)
    if (deep) oracleProbe(0x7FCA8114u, c); // RL-NX (Stage167)
#endif
    // Allocate guest stack frame (0x98) to pass stack pointers to f_7FCA7980_reg.
    const u32 savedLr = c.lr;
    const u32 savedSp = c.r[1];
    const u32 sp = savedSp - 0x98u;
    wr32S(M, sp, savedSp);
    c.r[1] = sp;
    for (int i = 0; i < 3; ++i) {
        const u32 off = u32(i * 4);
        wr32S(M, sp + 0x24u + off, fbits(sdir[i]));
        wr32S(M, sp + 0x3Cu + off, fbits(ctr[i]));
        wr32S(M, sp + 0x48u + off, fbits(hext[i]));
        wr32S(M, sp + 0x54u + off, fbits(sdir[i]));
        wr32S(M, sp + 0x60u + off, fbits(rel[i]));
    }
    wr32S(M, sp + 0x78u, fbits(tMin));
    wr32S(M, sp + 0x7Cu, u32(hitAxis));

    const s32 savedHitAxis = hitAxis;
    c.f[1] = c.ps1[1] = s2d(fbits(radius));
    c.lr = 0x7FCA8344u;
    const u32 subRes = f_7FCA7980_reg(c, sp + 0x60u, sp + 0x54u, sp + 0x48u,
                                      sp + 0x6Cu, sp + 0x78u, sp + 0x7Cu, radius, radius);
    if ((subRes & 0xFFu) == 0u) {
        c.r[1] = savedSp;
        c.lr = savedLr;
        c.r[3] = 0u;
        return;
    }

    const float tHit = bflt(rd32S(M, sp + 0x78u));
    const s32 newHitAxis = s32(rd32S(M, sp + 0x7Cu));
    wr32F(M, hitOut + 0x3Cu, fbits(tHit));
    wr32F(M, hitOut + 0x24u, 0u);
    wr32F(M, hitOut + 0x28u, 0u);
    wr32F(M, hitOut + 0x2Cu, 0u);

    float pos[3];
    for (int i = 0; i < 3; ++i) {
        pos[i] = fmaF(sdir[i], tHit, orig[i]);
        wr32F(M, hitOut + 0x0Cu + u32(i * 4), fbits(pos[i]));
        wr32F(M, hitOut + 0x00u + u32(i * 4), fbits(pos[i]));
    }

    if (savedHitAxis == 0) {
        wr32F(M, hitOut + 0x24u, fbits(fneg_(dir[0])));
        wr32F(M, hitOut + 0x28u, fbits(fneg_(dir[1])));
        wr32F(M, hitOut + 0x2Cu, fbits(fneg_(dir[2])));
    } else if (savedHitAxis > 0) {
        const u32 axOff = u32(savedHitAxis - 1) * 4u;
        wr32F(M, hitOut + 0x24u + axOff, fbits(oneF));
        wr32F(M, hitOut + axOff, fbits(pos[savedHitAxis - 1] - radius));
    } else {
        const u32 axIdx = u32(-savedHitAxis - 1);
        const u32 axOff = axIdx * 4u;
        wr32F(M, hitOut + 0x24u + axOff, fbits(negOneF));
        wr32F(M, hitOut + axOff, fbits(pos[axIdx] + radius));
    }

    if (newHitAxis == 0) {
        const u32 nx = fbits(fneg_(dir[0]));
        const u32 ny = fbits(fneg_(dir[1]));
        const u32 nz = fbits(fneg_(dir[2]));
        wr32F(M, hitOut + 0x24u, nx);
        wr32F(M, hitOut + 0x28u, ny);
        wr32F(M, hitOut + 0x2Cu, nz);
        wr32F(M, hitOut + 0x30u, nx);
        wr32F(M, hitOut + 0x34u, ny);
        wr32F(M, hitOut + 0x38u, nz);
    } else if (newHitAxis == 4) {
        float cp[3];
        for (int i = 0; i < 3; ++i) {
            cp[i] = bflt(rd32S(M, sp + 0x6Cu + u32(i * 4))) + ctr[i];
            wr32F(M, hitOut + u32(i * 4), fbits(cp[i]));
            wr32F(M, hitOut + 0x30u + u32(i * 4), fbits(pos[i] - cp[i]));
        }
        c.r[3] = hitOut + 0x30u;
        c.lr = 0x7FCA84CCu;
        f_7FC90D50(c);
    } else {
        wr32F(M, hitOut + 0x30u, rd32F(M, hitOut + 0x24u));
        wr32F(M, hitOut + 0x34u, rd32F(M, hitOut + 0x28u));
        wr32F(M, hitOut + 0x38u, rd32F(M, hitOut + 0x2Cu));
    }

    c.r[1] = savedSp;
    c.lr = savedLr;
    c.r[3] = 1u;
}

// ============================================================================
// 10. 0x80035284: GXLoadTexObj (Stage 166)
// Eliminates indirect dispatch() + f_7FD40B78 + MoveNodeFrontHot + GXLoadTexObjPreLoaded
// chain across 152 call sites (1,829 samples in build 4929).
// ============================================================================
static bool gxLoadTexObjNative(Ctx& c, u32 texAddr, u32 unit) noexcept {
    const u32 sp = c.r[1];
    if (unit >= 8u || sp < 0x80000028u || sp > 0x8FFFFFF8u) return false;
    if (g_trace || RT_WATCHING() || (g_irqPending && !g_oracleIo) || !gxNativeFifoReady()) return false;
    u8* const texture = spineWrite(texAddr, 32u);
    if (!texture || !(texture[31] & 2u)) return false;
    if (!inArenaN(sp - 40u, 48u)) return false;
    const u32 gxAddr = ld32be(arenaPtr(0x80095B60u));
    if (!inArenaN(gxAddr, 0x4F4u)) return false;
    u8* const state = arenaPtr(gxAddr);
    const u32 cb = ld32be(state + 0x410u);
    u32 regAddr = 0u;
    u8* lruList = nullptr;
    u8* lruNode = nullptr;
    u8* lruLinks[3] = {nullptr, nullptr, nullptr};
    u32 lruNodeAddr = 0u, lruHeadAddr = 0u, lruPrevAddr = 0u, lruNextAddr = 0u;
    bool doLruMove = false;
    if (cb == 0x7FD40B78u) {
        const u32 ud = ld32be(texture + 0x10u);
        if ((ud & 0xC0000000u) == 0u) return false;
        const u32 slot = (ud >> 16) & 0xFu;
        if ((ud & (1u << slot)) != 0u) return false;
        const u32 mgrAddr = ld32be(arenaPtr(0x80096230u));
        const u8* const mgr = spineRead(mgrAddr, 0x1FCu);
        if (!mgr) return false;
        const u32 listAddr = ld32be(mgr + 0x1F8u);
        lruList = spineWrite(listAddr, 24u);
        if (!lruList) return false;
        lruNodeAddr = ld32be(lruList + 20u) + 16u * slot;
        lruHeadAddr = ld32be(lruList + 12u);
        if (lruNodeAddr != lruHeadAddr) {
            lruNode = spineWrite(lruNodeAddr, 8u);
            if (!lruNode || nativeOverlap(lruList, 24u, lruNode, 8u)) return false;
            lruPrevAddr = ld32be(lruNode);
            lruNextAddr = ld32be(lruNode + 4u);
            const u32 addrs[3] = {lruPrevAddr, lruNextAddr, lruHeadAddr};
            for (unsigned i = 0u; i < 3u; ++i) {
                if (!addrs[i]) continue;
                lruLinks[i] = spineWrite(addrs[i], 8u);
                if (!lruLinks[i] || nativeOverlap(lruLinks[i], 8u, lruList, 24u) || nativeOverlap(lruLinks[i], 8u, lruNode, 8u))
                    return false;
                for (unsigned j = 0u; j < i; ++j)
                    if (lruLinks[j] && lruLinks[j] != lruLinks[i] && nativeOverlap(lruLinks[i], 8u, lruLinks[j], 8u)) return false;
            }
            doLruMove = true;
        }
        regAddr = mgrAddr + 8u + (slot << 4);
    } else if (cb == 0x7FD40CB4u) {
        const u32 mgrAddr = ld32be(arenaPtr(0x80096230u));
        regAddr = mgrAddr + 8u + (ld32be(texture + 0x10u) << 4);
    } else {
        return false;
    }
    u8* const region = spineWrite(regAddr, 8u);
    if (!region) return false;
    u8* const savedLR = arenaPtr(sp + 4u);
    if (nativeOverlap(texture, 32u, region, 8u) ||
        nativeOverlap(texture, 32u, state, 0x4F4u) ||
        nativeOverlap(region, 8u, state, 0x4F4u) ||
        nativeOverlap(savedLR, 4u, texture, 32u) ||
        nativeOverlap(savedLR, 4u, region, 8u) ||
        nativeOverlap(savedLR, 4u, state, 0x4F4u)) {
        return false;
    }
    // RL-NX (Stage166): Commit LRU list move ONLY after all spans and overlaps are validated.
    if (doLruMove) {
        u32 tail = ld32be(lruList + 16u);
        if (lruNodeAddr == tail) { tail = lruPrevAddr; st32be(lruList + 16u, tail); }
        if (lruLinks[0]) st32be(lruLinks[0] + 4u, lruNextAddr);
        if (lruLinks[1]) st32be(lruLinks[1], lruPrevAddr);
        if (lruLinks[2]) st32be(lruLinks[2], lruNodeAddr);
        if (!tail) st32be(lruList + 16u, lruNodeAddr);
        st32be(lruNode + 4u, lruHeadAddr);
        st32be(lruNode, 0u);
        st32be(lruList + 12u, lruNodeAddr);
    }
    const u8* const ids = arenaPtr(0x80095B78u);
    u32 words[6] = {ld32be(texture), ld32be(texture + 4u), ld32be(texture + 8u),
                    ld32be(region), ld32be(region + 4u), ld32be(texture + 12u)};
    u8 pkt[30];
    for (unsigned i = 0u; i < 6u; ++i) {
        words[i] = (words[i] & 0xFFFFFFu) | (u32(ids[8u * i + unit]) << 24);
        pkt[i * 5u] = 0x61;
        st32be(pkt + i * 5u + 1u, words[i]);
    }
    st32be(savedLR, c.lr);
    st32be(texture, words[0]);
    st32be(texture + 4u, words[1]);
    st32be(texture + 8u, words[2]);
    st32be(region, words[3]);
    st32be(region + 4u, words[4]);
    st32be(texture + 12u, words[5]);
    gxNativeFifoAppend(pkt, 30u);
    st32be(state + 0x45Cu + unit * 4u, words[2]);
    st32be(state + 0x47Cu + unit * 4u, words[0]);
    st32be(state + 0x4F0u, ld32be(state + 0x4F0u) | 1u);
    state[2] = 0;
    state[3] = 1;
    c.r[3] = c.r[4] = gxAddr;
    return true;
}

void hle_GXLoadTexObjHot(Ctx& c) {
#if defined(RL_NX_ORACLE)
    oracleProbe(0x80035284u, c);
#endif
    if (gxLoadTexObjNative(c, c.r[3], c.r[4])) [[likely]] return;
    f_80035284_orig(c);
}

// ============================================================================
// 11. 0x7FC836DC: Animated Billboard/Particle Quad Renderer (Stage 166)
// Straight-line 172-insn leaf (2,239 samples in build 4929).
// Uses non-contracted float mul/add/sub to match PPC fmuls/fadds bit-for-bit.
// ============================================================================
#if !defined(__clang__)
#pragma GCC push_options
#pragma GCC optimize("fp-contract=off")
#endif
void hle_BillboardQuadDrawHot(Ctx& c) {
#if defined(__clang__)
#pragma clang fp contract(off)
#endif
#if defined(RL_NX_ORACLE)
    oracleProbe(0x7FC836DCu, c);
#endif
    const u32 pAddr = c.r[3];
    const u32 savedSp = c.r[1];
    const u32 savedLr = c.lr;
    if (g_trace || RT_WATCHING() || (g_irqPending && !g_oracleIo) || !gxNativeFifoReady() ||
        savedSp < 0x800000C0u || savedSp > 0x8FFFFFF8u || !inArenaN(savedSp - 0xB8u, 0xC0u)) [[unlikely]] {
        f_7FC836DC_orig(c);
        return;
    }
    u8* const p = spineWrite(pAddr, 0x48u);
    const u8* const sysCam = spineRead(0x7FDF3BC0u, 4u);
    if (!p || !sysCam) [[unlikely]] {
        f_7FC836DC_orig(c);
        return;
    }
    const u32 camPtr = ld32be(sysCam);
    if (!camPtr) [[unlikely]] {
        f_7FC836DC_orig(c);
        return;
    }
    const u8* const mat = spineRead(camPtr + 0x44u, 0x28u);
    if (!mat) [[unlikely]] {
        f_7FC836DC_orig(c);
        return;
    }

    const float px = bflt(ld32be(p + 0x00u));
    const float py = bflt(ld32be(p + 0x04u));
    const float pz = bflt(ld32be(p + 0x08u));
    const float scale = bflt(ld32be(p + 0x24u));
    const float alpha2f = bflt(ld32be(p + 0x2Cu));
    const float sinA = bflt(ld32be(p + 0x30u));
    const float cosA = bflt(ld32be(p + 0x34u));
    const float frameTime = bflt(ld32be(p + 0x3Cu));

    const float m00 = bflt(ld32be(mat + 0x00u)), m01 = bflt(ld32be(mat + 0x04u));
    const float m10 = bflt(ld32be(mat + 0x10u)), m11 = bflt(ld32be(mat + 0x14u));
    const float m20 = bflt(ld32be(mat + 0x20u)), m21 = bflt(ld32be(mat + 0x24u));

    const float c1 = bflt(ld32be(arenaPtr(0x800989C4u)));
    const float c255 = bflt(ld32be(arenaPtr(0x80098A04u)));

    const s32 idx1 = fctiwz_(double(frameTime));
    if (u32(idx1) > 6u) [[unlikely]] {
        f_7FC836DC_orig(c);
        return;
    }
    s32 idx0 = idx1 - 1;
    if (idx0 < 0) idx0 = 6;

    // Allocate guest stack frame and save LR before calling GX helpers.
    const u32 frameSp = savedSp - 0xB8u;
    st32be(arenaPtr(savedSp + 4u), savedLr);
    c.r[1] = frameSp;

    const u32 tex0 = 0x7FDF391Cu + u32(idx0) * 32u;
    const u32 tex1 = 0x7FDF391Cu + u32(idx1) * 32u;
    if (!gxLoadTexObjNative(c, tex0, 0u)) {
        c.r[3] = tex0; c.r[4] = 0u; c.lr = 0x7FC8375Cu; // RL-NX (Stage167): the original's return address
        f_80035284_orig(c);
    }
    if (!gxLoadTexObjNative(c, tex1, 1u)) {
        c.r[3] = tex1; c.r[4] = 1u; c.lr = 0x7FC83770u; // RL-NX (Stage167): the original's return address
        f_80035284_orig(c);
    }

    // Blend alpha 1 -> GXSetTevColor(1, rgba) (use wr8/rd32 so VM eviction across guest calls cannot dangle p).
    const u64 biasBits = (u64(ld32be(arenaPtr(0x800989D0u))) << 32) | u64(ld32be(arenaPtr(0x800989D4u)));
    const double idx1D = bdbl(0x4330000000000000ull | u64(u32(idx1) ^ 0x80000000u)) - bdbl(biasBits);
    const float frac = float(double(frameTime) - idx1D);
    const u8 a1 = u8(fctiwz_(double(float(c255 * float(c1 - frac)))));
    wr8(pAddr + 0x47u, a1);
    const u32 rgba1 = rd32(pAddr + 0x44u);
    st32be(arenaPtr(savedSp - 0x98u), rgba1);
    c.r[3] = 1u; c.r[4] = savedSp - 0x98u; c.lr = 0x7FC837D4u;
    f_800366EC(c);

    // Blend alpha 2 -> GXSetTevColor(2, rgba)
    const u8 a2 = u8(fctiwz_(double(alpha2f)));
    wr8(pAddr + 0x47u, a2);
    const u32 rgba2 = rd32(pAddr + 0x44u);
    st32be(arenaPtr(savedSp - 0x9Cu), rgba2);
    c.r[3] = 2u; c.r[4] = savedSp - 0x9Cu; c.lr = 0x7FC837FCu;
    f_800366EC(c);

    // Rotated & scaled billboard diagonals (bit-exact float mul/add/sub, no FMA contraction).
    const float a0 = (cosA * m00) + (sinA * m01);
    const float a1v = (cosA * m10) + (sinA * m11);
    const float a2v = (cosA * m20) + (sinA * m21);
    const float b0 = (cosA * m01) - (sinA * m00);
    const float b1 = (cosA * m11) - (sinA * m10);
    const float b2 = (cosA * m21) - (sinA * m20);

    const float d1_0 = scale * (a0 + b0);
    const float d1_1 = scale * (a1v + b1);
    const float d1_2 = scale * (a2v + b2);
    const float d2_0 = scale * (-a0 + b0);
    const float d2_1 = scale * (-a1v + b1);
    const float d2_2 = scale * (-a2v + b2);

    c.r[3] = 0u; c.lr = 0x7FC838ACu; // RL-NX (Stage167): the original's return address
    f_80037BB4(c);
    c.r[3] = 0x80u; c.r[4] = 0u; c.r[5] = 4u; c.lr = 0x7FC838BCu; // RL-NX (Stage167): the original's return address
    f_80033130(c);

    u8 pkt[56];
    auto putVtx = [&](unsigned off, float vx, float vy, float vz, u8 u, u8 v) {
        st32be(pkt + off + 0u, fbits(vx));
        st32be(pkt + off + 4u, fbits(vy));
        st32be(pkt + off + 8u, fbits(vz));
        pkt[off + 12u] = u;
        pkt[off + 13u] = v;
    };
    putVtx(0u,  px + d2_0, py + d2_1, pz + d2_2, 0u, 0u);
    putVtx(14u, px + d1_0, py + d1_1, pz + d1_2, 1u, 0u);
    putVtx(28u, px - d2_0, py - d2_1, pz - d2_2, 1u, 1u);
    putVtx(42u, px - d1_0, py - d1_1, pz - d1_2, 0u, 1u);
    gxNativeFifoAppend(pkt, 56u);

    c.r[1] = savedSp;
    c.lr = savedLr;
    c.r[3] = 0u;
    c.r[4] = 0xCC010000u;
}
#if !defined(__clang__)
#pragma GCC pop_options
#endif

}  // namespace rt
