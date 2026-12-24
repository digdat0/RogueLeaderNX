// RL-NX (Stage173): the arithmetic of one height-terrain vertex (11 bytes: x, height, z, shade, blend, normal), shared by the
// strip natives (hle_hot_culling.cpp) and the terrain vertex jobs (hle_terrain_build.cpp). Moved here unchanged.
#pragma once
#include "runtime.h"
#include <cstring>
namespace rt {
static inline void st16beLeaf(u8* p, u16 v) {
    const u16 be = __builtin_bswap16(v);
    memcpy(p, &be, 2);
}

static inline u16 qS16Leaf(float v, float scale) {
    float f = v * scale;
    if (!(f >= -32768.0f)) f = -32768.0f;
    if (f > 32767.0f) f = 32767.0f;
    return u16(s16(s32(f)));
}
static inline u8 qU8Leaf(float v, float scale) {
    float f = v * scale;
    if (!(f >= 0.0f)) f = 0.0f;
    if (f > 255.0f) f = 255.0f;
    return u8(s32(f));
}
static inline u8 qS8Leaf(float v, float scale) {
    float f = v * scale;
    if (!(f >= -128.0f)) f = -128.0f;
    if (f > 127.0f) f = 127.0f;
    return u8(s8(s32(f)));
}
static inline u8* emitTerrainVertRaw(u8* out, u32 x, u32 z, const u8* v4, const u8* c1, u8 blend) {
    st16beLeaf(out + 0, u16(x));
    st16beLeaf(out + 2, u16(s16(s32(s8(v4[0])) << 7)));
    st16beLeaf(out + 4, u16(z));
    out[6] = c1[0];
    out[7] = blend;
    out[8] = v4[1];
    out[9] = v4[2];
    out[10] = v4[3];
    return out + 11;
}
static inline u8* emitTerrainVertFull(u8* out, u32 x, u32 z,
                                      float a0, float a1, float b0, float b1, float c0, float blend) {
    st16beLeaf(out + 0, u16(x));
    st16beLeaf(out + 2, qS16Leaf(a0, 128.0f));
    st16beLeaf(out + 4, u16(z));
    out[6] = qU8Leaf(c0, 1.0f);
    out[7] = qU8Leaf(blend, 256.0f);
    out[8] = qS8Leaf(a1, 1.0f);
    out[9] = qS8Leaf(b0, 1.0f);
    out[10] = qS8Leaf(b1, 1.0f);
    return out + 11;
}

// RL-NX (Stage180): a vertex of the swaying ground: the blend byte holds the height above the cell, unscaled.
static inline u8* emitSwayVertex(u8* out, u32 x, u32 z, float h, float ny, float gx, float gz, float shade, float depth) {
    st16beLeaf(out + 0, u16(x));
    st16beLeaf(out + 2, qS16Leaf(h, 128.0f));
    st16beLeaf(out + 4, u16(z));
    out[6] = qU8Leaf(shade, 1.0f);
    out[7] = qU8Leaf(depth, 1.0f);
    out[8] = qS8Leaf(ny, 1.0f);
    out[9] = qS8Leaf(gx, 1.0f);
    out[10] = qS8Leaf(gz, 1.0f);
    return out + 11;
}

// Stage 142. The four signed channels are bounded by [-128,127].
// Doubled endpoints (including half-step seams) times a Q16 weight give
// Q17 numerators in [-2^24,2^24], exactly representable by the guest FMA.
// The unsigned color can exceed that bound, so keep its single rounding.
static inline u8* mixStrip142(u8* out, u32 x, u32 z, const u8* lo, const u8* a, const u8* b,
                             u32 weight, float color, float blend, bool fast) {
    if (!fast) {
        const float t = float(weight) / 65536.0f;
        auto mix = [&](int k) {
            const float m = (s8(a[k]) + s8(b[k])) * 0.5f;
            return fmaF(m - s8(lo[k]), t, float(s8(lo[k])));
        };
        return emitTerrainVertFull(out,x,z,mix(0),mix(1),mix(2),mix(3),color,blend);
    }
    using Bytes = s8 __attribute__((vector_size(4)));
    using Vec = s32 __attribute__((vector_size(16)));
    auto load = [](const u8* src) {
        Bytes v;
        memcpy(&v,src,4);
        return __builtin_convertvector(v,Vec);
    };
    const Vec base = load(lo);
    const Vec q = base * 131072 + (load(a) + load(b) - base * 2) * s32(weight);
    // Signed division by a power of two truncates toward zero like QPS.
    const Bytes normals = __builtin_convertvector(q / 131072,Bytes);
    st16beLeaf(out,u16(x));
    st16beLeaf(out+2,u16(q[0] / 1024));
    st16beLeaf(out+4,u16(z));
    out[6] = qU8Leaf(color,1.0f);
    out[7] = qU8Leaf(blend,256.0f);
    out[8] = u8(normals[1]);
    out[9] = u8(normals[2]);
    out[10] = u8(normals[3]);
    return out+11;
}
} // namespace rt
