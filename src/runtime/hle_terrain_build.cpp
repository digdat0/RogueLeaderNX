// RL-NX (Stage173): the height terrain's vertices (Hoth and the other ground missions) as jobs for a core with time to spare.
//
// Once per terrain and frame the game rebuilds every visible terrain vertex: HeightTerrainBuild (7FCC0284) redirects the
// gather pipe to a memory buffer, and for each row record of each detail level HeightTerrainRow (7FCBF5B4) filters the
// shadow map and writes 11-byte vertices. That was about 2 ms of Core 1's frame in heavy Hoth. The row function returns
// nothing, writes nothing but those vertices and two scratch rows of shades, and only the GPU side reads the buffer. So the
// game thread now records the row's arguments and the address its vertices go to; the rows are built natively afterwards, by
// a Core 2 worker, or by whichever thread needs the result first (terrainJobsWait).
//
// What the rows read: the detail rings (7-byte cells: height, normal, shade, run count, run offset; moved by 7FCC8E10 at the
// next frame's start), the shadow run tables of the level and globals copied into Env. HeightTerrainFrame (7FCC163C) and
// HeapFree finish all rows before either can change. RL-NX (Stage174): HeapFree only for a block that holds any of it.
//
// Names follow the guest's registers where the arithmetic is copied from it.
#include "../../switch/src/native_jobs.h"
#include "funcs.h"
#include "runtime.h"
#include "native_span.h"
#include "terrain_vertex.h"
#include "hw/gx_fifo.h"
#include <atomic>
#include <cstdlib>
#include <cstring>
#include <vector>
#ifdef __SWITCH__
#include <arm_neon.h>
#include <switch.h>
#endif

namespace rt {
#if defined(RL_NX_PCTEST)
extern bool g_pcSide; // R2_COMPARE
#endif
namespace {
constexpr u32 kState = 0x7FDF5E60u, kRings = 0x7FDF6240u; // 7FCC0284 and 7FCC8E64
constexpr u32 kR2 = 0x8009EA20u, kR13 = 0x8009ADA0u;
constexpr u32 kMaxSpans = 20, kMaxRows = 4096, kMaxLevels = 8;
constexpr u32 kRowBytes = 11;

struct Ring { const u8* cells; s32 n, originX, originZ, headX, headZ; u32 bytes; }; // one level's cells, n * n, wrapped
// RL-NX (Stage180): the swaying ground (Yavin's jungle, water): its height and slope come from a wave table, not from the cell.
// The place in the table is 16 x 16 steps of 16 units, mixed with 16 x 16 steps of 256 units.
struct Wave {
    u16 fine[256], coarse[256]; // [state+78], [state+7C]: byte offsets, combined with xor
    const u8* height;           // [state+74] + 2 * phase [state+370]: s16 heights, 128 to the unit; the s8 slopes are 0x400 bytes on
    u32 guest, bytes;           // the part of the table in use
    float depth;                // [state+378]: height above the cell -> the vertex's blend byte
};
struct Env {
    Wave wave;               // RL-NX (Stage180): set only in builds with swaying rows
    Ring ring[kMaxLevels + 1];
    s32 lastLevel;           // the coarsest: no seam to a coarser one
    float eyeX, eyeZ;        // +328, +330
    float curve, scale, two; // r2-5870, r2-5878, r2-5874
    float one, far;          // 80099234, 80099230: the blend's full weight, the height distant vertices sink to
    s32 lit, litLow;         // +368, +36C: the light's position on a run table and the shade at its edge
    u32 tables;              // +80: guest pointers of the run tables, one per 128 units of z
};
struct Row {
    u32 spans[kMaxSpans];    // first and last column of each visible span
    s32 level, step, z, count;
    float near2, invRange;   // f1, f2 of 7FCBF5B4
    bool last;               // 33C4 strips (no seam), else 3494/37DC
    bool sways;              // RL-NX (Stage180): 3BC4, else 3D88/4748: the same strips over the wave table
    u32 offset, bytes;       // in the vertex buffer
};

// --- one row, natively ----------------------------------------------------------------------------------------------------
inline s32 toInt(float f) { // fctiwz
    if (!(f > -2147483648.0f)) return INT32_MIN;
    if (f >= 2147483648.0f) return INT32_MAX;
    return s32(f);
}
inline const u8* guest(u32 a, u32 n) { // MEM1 or a resident page; null otherwise
    return nativeSpan(a, n, false);
}

// 7FCC8E64: the cell of column x, row z in a ring, and the cells left before the ring wraps
struct Cell { u32 off; s32 cols, rows; };
inline Cell ringCell(const Ring& r, s32 x, s32 z) {
    const s32 col = ((r.n << 16) + r.headX + x - r.originX) % r.n, row = ((r.n << 16) + r.headZ + z - r.originZ) % r.n;
    if (col < 0 || row < 0) return {0, r.n, r.n};
    return {u32(row * r.n + col) * 7u, r.n - col, r.n - row};
}

// The shade of one cell: its own, or for a cell on a shadow's edge the run table's value at the light's position.
inline u32 cellShade(const Env& e, const u8* cell, const u8* table, u32 tableGuest, s32 col) {
    u32 v = cell[4];
    const s32 runs = s8(cell[5]);
    if (runs <= 0) return v;
    const u32 at = u32(col) << 1;
    const u8* p = table ? table + s32(at) : guest(tableGuest + at, 2);
    if (!p) return v;
    const u32 off = ((u32(p[0]) << 8) | p[1]) + cell[6];
    const u8* run = table ? table + off : guest(tableGuest + off, u32(runs));
    if (!run) return v;
    for (s32 k = 0; k < runs; ++k) {
        const s32 b = run[k];
        if (b > e.lit) {
            if (b == e.lit + 1) v = v == 0 ? u32(e.litLow) : 0xFFu - u32(e.litLow);
            break;
        }
        v ^= 0xFFu;
    }
    return v;
}

// 7FCBED90: the shades of a row's cells, smoothed 1-2-1 in both directions. The first two bytes of every line depend on what
// came before it, as in the original; no vertex reads them.
void smoothShades(const Env& e, const Ring& r, Cell at, u8* out, s32 step, s32 shift, const u32* spans, s32 count, s32 z0, s32 z1) {
    const u32 n = u32(r.n), rowWrap = (1u - n) * n, end = r.bytes;
    u32 left = u32(at.rows) - 1u, a0 = at.off, a1 = a0 + (left == 0 ? rowWrap : n) * 7u;
    left -= 1u;
    u32 a2 = a1 + (left == 0 ? rowWrap : n) * 7u;
    struct Table { u32 guest; const u8* host; };
    const auto table = [&](s32 z) -> Table {
        const u8* p = guest(e.tables + (u32(z >> 7) << 2), 4);
        const u32 g = p ? ld32be(p) : 0;
        const u32 o = g - kGuestRamBase; // a MEM1 table with room for its longest offset: read it directly
        return {g, o >= 0x4000u && o < kGuestRamSize - 0x40000u ? g_ram + o : nullptr}; // RL-NX (Stage180): columns from -4096
    };
    Table t1 = table(z0 - step), t2 = table(z0);
    u32 h0 = 0, h1 = 0; // the last two column sums
    const int log2 = __builtin_ctz(u32(step));
    const u8* const cells = r.cells;
    for (s32 z = z0; z <= z1; z += step) {
        const Table t0 = t1;
        t1 = t2;
        t2 = table(z + step);
        u32 c0 = a0, c1 = a1, c2 = a2;
        s32 cols = at.cols;
        for (s32 i = 0; i < count; i += 2) {
            s32 x = s32(spans[i] << 7) - step;
            const s32 xEnd = s32((spans[i + 1] + 1u) << 7) + step;
            bool flat = true;
            u32 streak = 0;
            while (x <= xEnd) {
                if (flat) {
                    // cells without runs, up to the last one before the ring wraps
                    u32 k = u32(xEnd - x) >> log2, done = 0;
                    if (k > 128u) k = 128u;
                    if (cols > 0 && k >= u32(cols)) k = u32(cols) - 1u;
                    const u32 top = std::max(c0, std::max(c1, c2));
                    if (k >= 4 && top < end && end - top >= 7u * k) {
                        const u32 bytes = 7u * k - 4u;
                        const u8 *a = cells + c0 + 4, *b = cells + c1 + 4, *d = cells + c2 + 4;
#if defined(__aarch64__) || defined(RL_NX_PCTEST)
                        if (51u <= bytes && k >= 8u) { // Stage 160's eight cells at a time
                            static constexpr u8 kIdx7[16] = {0, 7, 14, 21, 28, 35, 42, 62, 1, 8, 15, 22, 29, 36, 43, 63};
                            const uint8x16_t idx7 = vld1q_u8(kIdx7);
                            uint16x8_t carry = vsetq_lane_u16(u16(h1), vsetq_lane_u16(u16(h0), vdupq_n_u16(0), 6), 7);
                            const auto load = [&](const u8* p) __attribute__((always_inline)) {
                                const uint8x16x4_t t = {{vld1q_u8(p), vld1q_u8(p + 16), vld1q_u8(p + 32), vld1q_u8(p + 35)}};
                                return vqtbl4q_u8(t, idx7);
                            };
                            while (done + 8u <= k && 7u * done + 51u <= bytes) {
                                const uint8x16_t ga = load(a + 7u * done), gb = load(b + 7u * done), gd = load(d + 7u * done);
                                const uint8x8_t bad = vorr_u8(vget_high_u8(ga),
                                    vorr_u8(vcgt_s8(vreinterpret_s8_u8(vget_high_u8(gb)), vdup_n_s8(0)),
                                            vcgt_s8(vreinterpret_s8_u8(vget_high_u8(gd)), vdup_n_s8(0))));
                                if (vmaxv_u8(bad) != 0u) break;
                                const uint16x8_t v = vaddq_u16(vaddl_u8(vget_low_u8(ga), vget_low_u8(gd)), vshll_n_u8(vget_low_u8(gb), 1));
                                const uint16x8_t v1 = vextq_u16(carry, v, 7), v2 = vextq_u16(carry, v, 6);
                                vst1_u8(out + done, vshrn_n_u16(vaddq_u16(vaddq_u16(v2, v), vshlq_n_u16(v1, 1)), 4));
                                carry = v;
                                done += 8u;
                            }
                            h0 = vgetq_lane_u16(carry, 6);
                            h1 = vgetq_lane_u16(carry, 7);
                        }
#endif
                        for (; done < k; ++done) {
                            const u32 q = 7u * done;
                            const s32 runs = s8(a[q + 1]);
                            u32 v;
                            if (runs < 0) v = u32(-(runs * 256 + a[q + 2])); // a packed sum
                            else {
                                if (runs || s8(b[q + 1]) > 0 || s8(d[q + 1]) > 0) break;
                                v = a[q] + 2u * b[q] + d[q];
                            }
                            out[done] = u8((h0 + 2u * h1 + v) >> 4);
                            h0 = h1;
                            h1 = v;
                        }
                    }
                    c0 += 7u * done, c1 += 7u * done, c2 += 7u * done;
                    out += done;
                    cols -= s32(done);
                    x += step * s32(done);
                    flat = done >= 4 || cols == 1;
                    streak = 0;
                }
                const u8 *a = cells + (c0 < end ? c0 : 0), *b = cells + (c1 < end ? c1 : 0), *d = cells + (c2 < end ? c2 : 0);
                const s32 packed = s16((a[5] << 8) | a[6]);
                u32 v;
                if (packed < 0) {
                    v = u32(-packed);
                    streak = 0;
                } else {
                    const s32 col = x >> 7;
                    v = cellShade(e, a, t0.host, t0.guest, col) + (cellShade(e, b, t1.host, t1.guest, col) << 1) +
                        cellShade(e, d, t2.host, t2.guest, col);
                    if (!flat && a[5] == 0 && s8(b[5]) <= 0 && s8(d[5]) <= 0) {
                        if (++streak >= 2u) flat = true, streak = 0;
                    } else streak = 0;
                }
                *out++ = u8(s32(h0 + (h1 << 1) + v) >> 4);
                h0 = h1;
                h1 = v;
                const u32 adv = (--cols == 0 ? 1u - n : 1u) * 7u;
                c0 += adv, c1 += adv, c2 += adv;
                x += step;
            }
            if (i < count - 2) {
                if (cols <= 0) cols += s32(n);
                u32 skip = u32((s32((spans[i + 2] - spans[i + 1] - 1u) << 7) >> shift) - 3);
                cols -= s32(skip);
                if (cols <= 0) skip -= n;
                c0 += skip * 7u, c1 += skip * 7u, c2 += skip * 7u;
            }
        }
        left -= 1u;
        a0 = a1;
        a1 = a2;
        a2 += (left == 0 ? rowWrap : n) * 7u;
    }
}

// Where the four cell/shade cursors stand: 0-2 in the coarser level (this row's two neighbours in x or z), 3 in this level.
struct Cursors {
    const Ring* ring[4];
    u32 cell[4];
    s32 left[4], stride[4]; // cells before the ring wraps; the ring's width
    const u8* shade[4];
    const u8* at(int i) const { return ring[i]->cells + (cell[i] <= ring[i]->bytes - 7u ? cell[i] : 0u); }
};

// Vertices that keep their own height and shade.
inline u8* rawRun(u8* out, u32 x, u32 step, u32 z, const u8* cell, const u8* shade, u32 count, u8 blend) {
    const u64 tail = (u64(__builtin_bswap16(u16(z))) << 32) | (u64(blend) << 56);
    for (; count; --count, x += step, cell += 7, ++shade, out += kRowBytes) {
        const u64 v = u64(__builtin_bswap16(u16(x))) | (u64(__builtin_bswap16(u16(s32(s8(cell[0])) << 7))) << 16) | tail |
                      (u64(shade[0]) << 48);
        memcpy(out, &v, 8);
        memcpy(out + 8, cell + 1, 2);
        out[10] = cell[3];
    }
    return out;
}
// Whether the weight w(k) = w + k*dw + k(k-1)/2*ddw stays at or below 0 for k = 0..n, without wrapping (Stage 163).
inline bool neverBlends(u32 w, u32 dw, u32 ddw, s64 n) {
    const s64 a = s32(w), b = s32(dw), d = s32(ddw), last = a + n * b + (n * (n - 1) / 2) * d;
    if (a > 0 || last > 0 || last < INT32_MIN) return false;
    if (d < 0) return b <= 0;
    if (d > 0 && b < 0) {
        const s64 k = std::min(n, (-b + d - 1) / d);
        return std::min(std::min(a, last), a + k * b + (k * (k - 1) / 2) * d) >= INT32_MIN;
    }
    return true;
}
inline u8* rawStrip(u8* out, u32 x, u32 step, u32 z, Cursors& c, u32 count) { // cursor 3, over the ring's edge
    const u32 bytes = c.ring[3]->bytes, wrap = u32(c.stride[3]) * 7u;
    while (count) {
        u32 run = count;
        if (c.left[3] > 0 && u32(c.left[3]) < run) run = u32(c.left[3]);
        if (c.cell[3] >= bytes || bytes - c.cell[3] < run * 7u) c.cell[3] = 0; // never in a sound ring
        out = rawRun(out, x, step, z, c.at(3), c.shade[3], run, 0xFF);
        x += run * step;
        c.cell[3] += run * 7u;
        c.shade[3] += run;
        c.left[3] -= s32(run);
        count -= run;
        if (c.left[3] == 0) c.cell[3] -= wrap;
    }
    return out;
}

constexpr s32 kFullWeight = 0x08000000;
struct Weight { u32 w, dw; const u32 ddw; void next() { w += dw; dw += ddw; } };

// 7FCC33C4: the coarsest level; heights sink towards Env::far with distance.
u8* stripLast(const Env& e, u8* out, u32 x, u32 z, u32 count, u32 step, Weight w, Cursors& c) {
    const u32 wrap = u32(c.stride[3]) * 7u;
    for (; count; --count) {
        const u8* v = c.at(3);
        if (s32(w.w) > 0) {
            const float h = float(s8(v[0])), t = float(u16(s32(w.w) >> 11)) * (1.0f / 65536.0f);
            st16beLeaf(out, u16(x));
            st16beLeaf(out + 2, qS16Leaf(fmaF(e.far - h, t * t, h), 128.0f));
            st16beLeaf(out + 4, u16(z));
            out[6] = *c.shade[3];
            out[7] = 0xFF;
            memcpy(out + 8, v + 1, 3);
            out += kRowBytes;
        } else out = rawRun(out, x, step, z, v, c.shade[3], 1, 0xFF);
        x += step;
        w.next();
        c.cell[3] += 7u;
        ++c.shade[3];
        if (--c.left[3] == 0) c.cell[3] -= wrap;
    }
    return out;
}

// A vertex between its own level (cursor 3) and the coarser level's a and b (equal at a shared vertex).
inline u8* blend(const Env& e, u8* out, u32 x, u32 z, u32 w, const Cursors& c, int a, int b, float shade) {
    const float own = float(*c.shade[3]), t = float(u16(s32(w) >> 11)) * (1.0f / 65536.0f);
    return mixStrip142(out, x, z, c.at(3), c.at(a), c.at(b), s32(w) >> 11, fmaF(shade - own, t, own), e.one - t, true);
}
inline float halfway(const Cursors& c, int a, int b) { return float(*c.shade[a]) * 0.5f + float(*c.shade[b]) * 0.5f; }

// 7FCC3494: a line that also exists in the coarser level. 0 = the last shared vertex, 1 = the next one.
u8* stripAlong(const Env& e, u8* out, u32 x, u32 z, s32 pairs, u32 step, s32 seam, Weight w, Cursors& c) {
    const u32 wrap1 = u32(c.stride[1]) * 7u, wrap3 = u32(c.stride[3]) * 7u;
    if (!(c.left[3] & 1) && neverBlends(w.w, w.dw, w.ddw, s64(pairs) * 2)) {
        // the last vertex moves the cursor without a wrap test, like the general loop
        out = rawStrip(out, x, step, z, c, u32(pairs) * 2u);
        out = rawRun(out, x + u32(pairs) * 2u * step, step, z, c.at(3), c.shade[3], 1, 0xFF);
        for (s32 i = 0; i < pairs; ++i) {
            c.cell[0] = c.cell[1];
            c.cell[1] += 7u;
            if (--c.left[1] == 0) c.cell[1] -= wrap1;
        }
        c.shade[0] += pairs;
        c.shade[1] += pairs;
    } else {
        const auto shared = [&] {
            if (s32(w.w) >= kFullWeight) out = rawRun(out, x, 0, z, c.at(0), c.shade[0], 1, 0);
            else if (s32(w.w) <= 0) out = rawRun(out, x, 0, z, c.at(3), c.shade[3], 1, 0xFF);
            else out = blend(e, out, x, z, w.w, c, 0, 0, float(*c.shade[0]));
        };
        for (s32 i = 0; i < pairs; ++i) {
            shared();
            x += step;
            w.next();
            c.cell[3] += 7u, ++c.shade[3], --c.left[3];
            if (s32(w.w) <= 0) out = rawRun(out, x, 0, z, c.at(3), c.shade[3], 1, 0xFF);
            else if (s32(w.w) < kFullWeight) out = blend(e, out, x, z, w.w, c, 0, 1, halfway(c, 0, 1));
            else if (seam == 0) out = mixStrip142(out, x, z, c.at(0), c.at(0), c.at(1), 65536u, halfway(c, 0, 1), 0.0f, true);
            else {
                const int k = seam > 0 ? 1 : 0;
                out = rawRun(out, x + u32(seam), 0, z, c.at(k), c.shade[k], 1, 0);
            }
            x += step;
            w.next();
            c.cell[0] = c.cell[1];
            c.cell[1] += 7u, c.cell[3] += 7u;
            ++c.shade[0], ++c.shade[1], ++c.shade[3];
            if (--c.left[1] == 0) c.cell[1] -= wrap1;
            if (--c.left[3] == 0) c.cell[3] -= wrap3;
        }
        shared();
    }
    c.cell[3] += 7u, ++c.shade[3], --c.left[3];
    return out;
}

// 7FCC37DC: a line between two lines of the coarser level. 0 = the line before, 2 = the line after.
u8* stripBetween(const Env& e, u8* out, u32 x, u32 z, s32 pairs, u32 step, s32 seam, Weight w, Cursors& c) {
    const u32 wrap0 = u32(c.stride[0]) * 7u, wrap3 = u32(c.stride[3]) * 7u;
    const auto coarse = [&](int i) {
        c.cell[i] += 7u, ++c.shade[i];
        if (--c.left[i] == 0) c.cell[i] -= wrap0;
    };
    if (!(c.left[3] & 1) && neverBlends(w.w, w.dw, w.ddw, s64(pairs) * 2)) {
        out = rawStrip(out, x, step, z, c, u32(pairs) * 2u);
        out = rawRun(out, x + u32(pairs) * 2u * step, step, z, c.at(3), c.shade[3], 1, 0xFF);
        for (s32 i = 0; i < pairs; ++i) coarse(0), coarse(2);
    } else {
        const auto vertex = [&](int where) { // -1 the first, 1 the last, 0 between
            if (s32(w.w) <= 0) out = rawRun(out, x, 0, z, c.at(3), c.shade[3], 1, 0xFF);
            else if (s32(w.w) < kFullWeight) out = blend(e, out, x, z, w.w, c, 0, 2, halfway(c, 0, 2));
            else if (where == 0) out = mixStrip142(out, x, z, c.at(0), c.at(0), c.at(2), 65536u, halfway(c, 0, 2), 0.0f, true);
            else {
                const int k = where < 0 ? 0 : 2;
                out = rawRun(out, x, 0, z + u32(where * seam), c.at(k), c.shade[k], 1, 0);
            }
        };
        for (s32 i = 0; i < pairs; ++i) {
            vertex(i == 0 ? -1 : 0);
            x += step;
            w.next();
            coarse(0);
            c.cell[3] += 7u, ++c.shade[3], --c.left[3];
            vertex(0);
            x += step;
            w.next();
            coarse(2);
            c.cell[3] += 7u, ++c.shade[3];
            if (--c.left[3] == 0) c.cell[3] -= wrap3;
        }
        vertex(1);
    }
    c.cell[3] += 7u, ++c.shade[3], --c.left[3];
    return out;
}

// --- RL-NX (Stage180): the swaying strips ---
// They walk like the three above. A vertex is a sample of the wave table at its x, z; the slope is the difference between the
// samples d before and behind it, d being the step of the level the vertex belongs to.
struct Sway { float h, depth, ny, gx, gz, shade; };
struct WaveLine { // the table's place for one z
    const u16 *fine, *coarse;
    WaveLine(const Wave& v, u32 z) : fine(v.fine + (z & 0xF0u)), coarse(v.coarse + ((z >> 4) & 0xF0u)) {}
    u32 at(u32 x) const { return u32(fine[(x >> 4) & 15u] ^ coarse[(x >> 8) & 15u]); }
};
struct WaveRows { // the lines a vertex at z samples: its own and the two d away
    WaveLine mid, before, after;
    const Wave& v;
    u32 d;
    WaveRows(const Wave& wave, u32 z, u32 dist) : mid(wave, z), before(wave, z - dist), after(wave, z + dist), v(wave), d(dist) {}
    Sway at(u32 x, const u8* cell, const u8* shade) const {
        const u8 *p = v.height + mid.at(x), *g = v.height + 0x400u;
        const float h = float(s16((p[0] << 8) | p[1])) * (1.0f / 128.0f);
        return {h, (h - float(s8(cell[0]))) * v.depth, -float(d), float(s8(g[mid.at(x - d)]) - s8(g[mid.at(x + d)])),
                float(s8(g[before.at(x)]) - s8(g[after.at(x)])), float(shade[0])};
    }
};
inline Sway halfway(const Sway& a, const Sway& b) { // ny: twice the finer step, as the original's sum of two halves
    return {a.h * 0.5f + b.h * 0.5f, a.depth * 0.5f + b.depth * 0.5f, a.ny, a.gx * 0.5f + b.gx * 0.5f, a.gz * 0.5f + b.gz * 0.5f,
            a.shade * 0.5f + b.shade * 0.5f};
}
inline Sway mix(const Sway& a, const Sway& b, u32 w) {
    const float t = float(u16(s32(w) >> 11)) * (1.0f / 65536.0f);
    return {fmaF(b.h - a.h, t, a.h), fmaF(b.depth - a.depth, t, a.depth), fmaF(b.ny - a.ny, t, a.ny), fmaF(b.gx - a.gx, t, a.gx),
            fmaF(b.gz - a.gz, t, a.gz), fmaF(b.shade - a.shade, t, a.shade)};
}
inline u8* emit(u8* out, u32 x, u32 z, const Sway& v) {
    return emitSwayVertex(out, x, z, v.h, v.ny, v.gx, v.gz, v.shade, v.depth);
}
// 7FCC3BC4
u8* swayLast(const Env& e, u8* out, u32 x, u32 z, u32 count, u32 step, Weight w, Cursors& c) {
    const u32 wrap = u32(c.stride[3]) * 7u;
    const WaveRows own(e.wave, z, step);
    for (; count; --count) {
        Sway v = own.at(x, c.at(3), c.shade[3]);
        if (s32(w.w) > 0) {
            const float t = float(u16(s32(w.w) >> 11)) * (1.0f / 65536.0f);
            v.h = fmaF(e.far - v.h, t * t, v.h);
        }
        out = emit(out, x, z, v);
        x += step;
        w.next();
        c.cell[3] += 7u;
        ++c.shade[3];
        if (--c.left[3] == 0) c.cell[3] -= wrap;
    }
    return out;
}

// 7FCC3D88
u8* swayAlong(const Env& e, u8* out, u32 x, u32 z, s32 pairs, u32 step, s32 seam, Weight w, Cursors& c) {
    const u32 wrap1 = u32(c.stride[1]) * 7u, wrap3 = u32(c.stride[3]) * 7u;
    const WaveRows own(e.wave, z, step), wide(e.wave, z, step * 2u);
    const auto shared = [&] {
        if (s32(w.w) >= kFullWeight) { out = emit(out, x, z, wide.at(x, c.at(0), c.shade[0])); return; }
        Sway v = own.at(x, c.at(3), c.shade[3]);
        if (s32(w.w) > 0) v = mix(v, wide.at(x, c.at(0), c.shade[0]), w.w);
        out = emit(out, x, z, v);
    };
    for (s32 i = 0; i < pairs; ++i) {
        shared();
        x += step;
        w.next();
        c.cell[3] += 7u, ++c.shade[3], --c.left[3];
        if (s32(w.w) <= 0) out = emit(out, x, z, own.at(x, c.at(3), c.shade[3]));
        else {
            const Sway a = wide.at(x - step, c.at(0), c.shade[0]), b = wide.at(x + step, c.at(1), c.shade[1]);
            if (s32(w.w) < kFullWeight) out = emit(out, x, z, mix(own.at(x, c.at(3), c.shade[3]), halfway(a, b), w.w));
            else if (seam == 0) out = emit(out, x, z, halfway(a, b));
            else out = emit(out, x + u32(seam), z, seam > 0 ? b : a);
        }
        x += step;
        w.next();
        c.cell[0] = c.cell[1];
        c.cell[1] += 7u, c.cell[3] += 7u;
        ++c.shade[0], ++c.shade[1], ++c.shade[3];
        if (--c.left[1] == 0) c.cell[1] -= wrap1;
        if (--c.left[3] == 0) c.cell[3] -= wrap3;
    }
    shared();
    c.cell[3] += 7u, ++c.shade[3], --c.left[3];
    return out;
}

// 7FCC4748
u8* swayBetween(const Env& e, u8* out, u32 x, u32 z, s32 pairs, u32 step, s32 seam, Weight w, Cursors& c) {
    const u32 wrap0 = u32(c.stride[0]) * 7u, wrap3 = u32(c.stride[3]) * 7u;
    const WaveRows own(e.wave, z, step), wideA(e.wave, z - step, step * 2u), wideB(e.wave, z + step, step * 2u);
    const auto coarse = [&](int i) {
        c.cell[i] += 7u, ++c.shade[i];
        if (--c.left[i] == 0) c.cell[i] -= wrap0;
    };
    // where: -1 the first, 1 the last, 0 between; off: line 0's vertex is that far ahead in x, line 2's that far behind
    const auto vertex = [&](int where, u32 off) {
        if (s32(w.w) <= 0) { out = emit(out, x, z, own.at(x, c.at(3), c.shade[3])); return; }
        const Sway a = wideA.at(x + off, c.at(0), c.shade[0]), b = wideB.at(x - off, c.at(2), c.shade[2]);
        if (s32(w.w) < kFullWeight) out = emit(out, x, z, mix(own.at(x, c.at(3), c.shade[3]), halfway(a, b), w.w));
        else if (where == 0) out = emit(out, x, z, halfway(a, b));
        else out = emit(out, x, z + u32(where * seam), where < 0 ? a : b);
    };
    for (s32 i = 0; i < pairs; ++i) {
        vertex(i == 0 ? -1 : 0, 0);
        x += step;
        w.next();
        coarse(0);
        c.cell[3] += 7u, ++c.shade[3], --c.left[3];
        vertex(0, step);
        x += step;
        w.next();
        coarse(2);
        c.cell[3] += 7u, ++c.shade[3];
        if (--c.left[3] == 0) c.cell[3] -= wrap3;
    }
    vertex(1, 0);
    c.cell[3] += 7u, ++c.shade[3], --c.left[3];
    return out;
}

inline s32 shadeStride(const Row& r, s32 shift) { // 7FCBF1A8: shades in one line, two border cells per span included
    s32 n = 0;
    for (s32 i = 0; i < r.count; i += 2) n += (s32((r.spans[i + 1] + 1u) << 7) >> shift) + 3 - (s32(r.spans[i] << 7) >> shift);
    return n;
}

// 7FCBF5B4 with 7FCBF1A8: every vertex of the row's lines z*128 .. z*128+128
void buildRow(const Env& e, const Row& r, u8* out) {
    const s32 shift = 7 - (e.lastLevel - r.level), z0 = r.z << 7, z1 = (r.z + 1) << 7, step = r.step;
    const bool seam = r.level < e.lastLevel; // there is a coarser level
    // Not thread_local: the worker is a bare libnx thread, where Clang's thread pointer is not set up. The game thread, the
    // graphics thread, the render worker, the bridge and the worker can be here at once: one is always free.
    static struct { std::atomic_flag used = ATOMIC_FLAG_INIT; std::vector<u8> bytes; } pool[5];
    u32 slot = 0;
    while (pool[slot].used.test_and_set(std::memory_order_acquire)) slot = slot == 4u ? 0u : slot + 1u;
    std::vector<u8>& scratch = pool[slot].bytes;
    const s32 lines = 128 / step + 2, stride = shadeStride(r, shift), stride2 = seam ? shadeStride(r, shift + 1) : 0;
    const size_t own = size_t(lines) * size_t(stride) + 64, coarser = size_t(lines) * size_t(stride2) + 64;
    if (scratch.size() < own + coarser) scratch.resize(own + coarser);
    u8 *shades = scratch.data(), *shades2 = shades + own;

    const s32 x0 = s32(r.spans[0] << 7);
    const Ring& ring = e.ring[r.level];
    smoothShades(e, ring, ringCell(ring, (x0 >> shift) - 1, (z0 >> shift) - 1), shades, step, shift, r.spans, r.count, z0, z1);
    Cursors line{};
    s32 rows[4]{}, shadeRow[4] = {stride2, stride2, stride2, stride};
    const auto start = [&](int i, const Ring& g, s32 x, s32 z, const u8* shade) {
        const Cell at = ringCell(g, x, z);
        line.ring[i] = &g;
        line.cell[i] = at.off;
        line.left[i] = at.cols;
        line.stride[i] = g.n;
        line.shade[i] = shade;
        rows[i] = at.rows;
    };
    start(3, ring, x0 >> shift, z0 >> shift, shades + 2);
    if (seam) {
        const Ring& g = e.ring[r.level + 1];
        const s32 s = shift + 1, x = (x0 >> shift) >> 1, z = (z0 >> shift) >> 1;
        smoothShades(e, g, ringCell(g, (x0 >> s) - 1, (z0 >> s) - 1), shades2, step * 2, s, r.spans, r.count, z0, z1);
        start(0, g, x, z, shades2 + 2);
        start(1, g, x + 1, z, shades2 + 3);
        start(2, g, x, z + 1, shades2 + 2 + stride2);
    }
    const int first = seam ? 0 : 3;
    const float area = r.invRange * float(step * step); // f28
    const u32 ddw = u32(toInt(e.curve * area));
    bool between = false;
    for (s32 z = z0; z <= z1; z += step) {
        Cursors c = line;
        const float dz = float(z) - e.eyeZ, dz2 = dz * dz;
        for (s32 i = 0; i < r.count; i += 2) {
            const s32 x = s32(r.spans[i] << 7), xEnd = s32((r.spans[i + 1] + 1u) << 7);
            const float dx = float(x) - e.eyeX;
            const float d = dx * dx + dz2 - r.near2;
            const Weight w{u32(toInt(e.scale * (r.invRange * d))), u32(toInt(e.scale * (area + r.invRange * (float(step) * (e.two * dx))))), ddw};
            const s32 n = ((xEnd - x) >> (r.level + 4)) + 1;
            const s32 atSeam = ((z - z0) & 127) ? 0 : z == z0 ? -step : step;
            if (r.sways) { // RL-NX (Stage180)
                if (r.last) out = swayLast(e, out, u32(x), u32(z), u32(n), u32(step), w, c);
                else if (between) out = swayBetween(e, out, u32(x), u32(z), n >> 1, u32(step), step, w, c);
                else out = swayAlong(e, out, u32(x), u32(z), n >> 1, u32(step), atSeam, w, c);
            } else if (r.last) out = stripLast(e, out, u32(x), u32(z), u32(n), u32(step), w, c);
            else if (between) out = stripBetween(e, out, u32(x), u32(z), n >> 1, u32(step), step, w, c);
            else out = stripAlong(e, out, u32(x), u32(z), n >> 1, u32(step), atSeam, w, c);
            if (i < r.count - 2) {
                const s32 gap = s32((r.spans[i + 2] - r.spans[i + 1] - 1u) << 7) >> shift;
                for (int k = 3; k >= first; --k) {
                    if (c.left[k] <= 0) c.left[k] += c.stride[k];
                    s32 skip = k == 3 ? gap - 1 : gap >> 1;
                    c.left[k] -= skip;
                    if (c.left[k] <= 0) skip -= c.stride[k];
                    c.cell[k] += u32(skip * 7);
                    c.shade[k] += k == 3 ? 2 : 3; // over the border cells
                }
            }
        }
        for (int k = 3; k >= (between ? first : 3); --k) {
            line.cell[k] += u32((--rows[k] == 0 ? (1 - line.stride[k]) * line.stride[k] : line.stride[k]) * 7);
            line.shade[k] += shadeRow[k];
        }
        between = !between;
    }
    pool[slot].used.clear(std::memory_order_release);
}

// --- the queue ------------------------------------------------------------------------------------------------------------
// One build at a time: the next one starts after every row of the last is done. A row is claimed through s_ticket, whose
// build number keeps a late claimer from taking a row of another build.
Env s_env;
Row s_rows[kMaxRows];
u8* s_target = nullptr;
std::atomic<u64> s_ticket{0};                 // build << 32 | rows << 16 | next row
std::atomic<u32> s_done{0};
std::atomic<uintptr_t> s_begin{0}, s_end{0};  // the vertices still being built; 0: none
// A row can be stuck: its builder is the worker, interrupted by the bridge on the same core. A thread that needs the vertices then
// builds that row again itself (the same bytes to the same place). s_rowBuild: the last build each row was finished for.
std::atomic<u32> s_rowBuild[kMaxRows]{};
std::atomic<u32> s_again{0};                  // threads doing that; the next build waits for them
std::atomic<u64> s_stats[6]{};                // builds, rows, vertices, rows built by the game thread, by the graphics thread, refused builds

bool takeRow(int who) {
    u64 t = s_ticket.load(std::memory_order_acquire);
    do {
        if ((t & 0xFFFFu) >= ((t >> 16) & 0xFFFFu)) return false;
    } while (!s_ticket.compare_exchange_weak(t, t + 1, std::memory_order_acq_rel, std::memory_order_acquire));
    const Row& r = s_rows[t & 0xFFFFu];
    buildRow(s_env, r, s_target + r.offset);
    s_rowBuild[t & 0xFFFFu].store(u32(t >> 32), std::memory_order_release);
    if (who) s_stats[2 + who].fetch_add(1, std::memory_order_relaxed);
    s_done.fetch_add(1, std::memory_order_acq_rel);
    return true;
}
inline void rowPause(u32 spin) {
#ifdef __SWITCH__
    if (spin > 200) svcSleepThread(5000);
#else
    (void)spin;
#endif
}
// The game thread, before anything of a build may change: every row done, nobody left inside one.
void finishBuild() {
    if (!s_begin.load(std::memory_order_acquire)) return;
    while (takeRow(1)) {}
    const u32 rows = u32(s_ticket.load(std::memory_order_acquire) >> 16) & 0xFFFFu;
#ifdef __SWITCH__
    // RL-NX (Stage174): a row the worker holds may be stuck behind the bridge on Core 2. Lift the worker over it until the row
    // is done (about 20 us) instead of sleeping here: that cost the game thread 0.9 ms per frame in heavy Hoth (build 4962).
    bool lifted = false;
    for (u32 spin = 0; s_done.load(std::memory_order_acquire) < rows; ++spin) {
        if (spin == 100u) lifted = rlnxTerrainLift(true);
        rowPause(lifted && spin < 20000u ? 0u : spin);
    }
    if (lifted) rlnxTerrainLift(false);
#else
    for (u32 spin = 0; s_done.load(std::memory_order_acquire) < rows; ++spin) rowPause(spin);
#endif
    s_begin.store(0, std::memory_order_seq_cst); // from here no thread starts on a row again (see waitRows)
    for (u32 spin = 0; s_again.load(std::memory_order_seq_cst); ++spin) rowPause(spin);
}
// The other threads, before they read the vertices
void waitRows() {
    if (!s_begin.load(std::memory_order_acquire)) return;
    while (takeRow(2)) {}
    s_again.fetch_add(1, std::memory_order_seq_cst);
    if (s_begin.load(std::memory_order_seq_cst)) { // the build cannot end before s_again is 0
        const u64 t = s_ticket.load(std::memory_order_acquire);
        const u32 build = u32(t >> 32), rows = u32(t >> 16) & 0xFFFFu;
        for (u32 i = 0; i < rows; ++i) {
            bool ready = false;
            for (int spin = 0; spin < 400 && !ready; ++spin) ready = s_rowBuild[i].load(std::memory_order_acquire) == build; // about to be done?
            if (ready) continue;
            const Row& r = s_rows[i];
            buildRow(s_env, r, s_target + r.offset);
            s_rowBuild[i].store(build, std::memory_order_release);
        }
    }
    s_again.fetch_sub(1, std::memory_order_seq_cst);
}

#ifdef __SWITCH__
UEvent s_work;
std::atomic<bool> s_stop{false}, s_sleeping{false};
bool s_started = false;
void workerLoop(void*) {
    while (!s_stop.load(std::memory_order_acquire)) {
        if (takeRow(0)) continue;
        s_sleeping.store(true, std::memory_order_seq_cst);
        const u64 t = s_ticket.load(std::memory_order_seq_cst);
        if ((t & 0xFFFFu) >= ((t >> 16) & 0xFFFFu) && !s_stop.load(std::memory_order_acquire))
            (void)waitSingle(waiterForUEvent(&s_work), 50'000'000);
        s_sleeping.store(false, std::memory_order_release);
    }
}
#endif

// --- recording on the game thread -----------------------------------------------------------------------------------------
bool s_recording = false, s_refused = false;
s32 s_zMin = 0, s_zMax = 0; // RL-NX (Stage174): the rows' z, for the run tables they can read
u32 s_rowCount = 0, s_bytes = 0;

bool openEnv() {
    const auto w = [](u32 o) { return rd32(kState + o); }; // it straddles a page
    if (rd8(kR13 + 0xFFFF8FFEu) == 0 || rd64(kR2 + 0xFFFFA770u) != 0x4330000080000000ull) return false; // vertex by vertex, never seen
    s_env.lastLevel = s32(w(0x18));
    if (s_env.lastLevel < 0 || s_env.lastLevel >= s32(kMaxLevels)) return false;
    for (s32 i = 0; i <= s_env.lastLevel; ++i) {
        const u32 p = kRings + 28u * u32(i), n = rd32(p + 0x14u), cells = rd32(p + 0x28u);
        if (n < 4 || n > 1024) return false;
        // MEM1 only: a page of the paged area could be evicted while a row is being built
        const u32 o = cells - kGuestRamBase, bytes = n * n * 7u;
        if (o >= kGuestRamSize || bytes > kGuestRamSize - o) return false;
        s_env.ring[i] = {g_ram + o, s32(n), s32(rd32(p + 0x18u)), s32(rd32(p + 0x1Cu)), s32(rd32(p + 0x20u)), s32(rd32(p + 0x24u)), bytes};
    }
    s_env.eyeX = bflt(w(0x328));
    s_env.eyeZ = bflt(w(0x330));
    s_env.lit = s32(w(0x368));
    s_env.litLow = s32(w(0x36C));
    s_env.tables = w(0x80);
    s_env.curve = bflt(rd32(kR2 + 0xFFFFA790u));
    s_env.scale = bflt(rd32(kR2 + 0xFFFFA788u));
    s_env.two = bflt(rd32(kR2 + 0xFFFFA78Cu));
    s_env.one = bflt(rd32(0x80099234u));
    s_env.far = bflt(rd32(0x80099230u));
    return s_env.one == 1.0f;
}

// RL-NX (Stage180): the wave table, once per build, at its first swaying row. The phase moves in 7FCBD414 at the next frame's
// start, after terrainJobsFinish; the offsets are copied, the heights are read in place.
bool s_waveOpen = false;
bool openWave() {
    const auto w = [](u32 o) { return rd32(kState + o); };
    Wave& v = s_env.wave;
    const u32 fine = w(0x78), coarse = w(0x7C), phase = w(0x370);
    const u8 *a = nativeSpan(fine, 512u, false), *b = nativeSpan(coarse, 512u, false);
    if (!a || !b || ((fine | coarse) & 511u) || phase > 0x100000u) return false; // the game puts the place into the pointer's low bits
    u32 bits = 0;
    for (u32 i = 0; i < 256; ++i) {
        v.fine[i] = u16((a[2 * i] << 8) | a[2 * i + 1]);
        v.coarse[i] = u16((b[2 * i] << 8) | b[2 * i + 1]);
        bits |= u32(v.fine[i] | v.coarse[i]);
    }
    v.guest = w(0x74) + 2u * phase;
    v.bytes = 0x400u + bits + 2u; // no offset is larger than all their bits together
    const u32 o = v.guest - kGuestRamBase;
    if (o >= kGuestRamSize || v.bytes > kGuestRamSize - o) return false; // MEM1 only, as the rings
    v.height = g_ram + o;
    v.depth = bflt(w(0x378));
    return s_waveOpen = true;
}

bool wanted() {
#if defined(RL_NX_PCTEST)
    if (!g_pcSide) return false;
#endif
    static const bool off = [] { const char* p = std::getenv("R2_TERRAIN_JOBS"); return p && *p == '0'; }();
    return !off;
}
bool verifying() { static const bool on = [] { const char* p = std::getenv("R2_TERRAIN_VERIFY"); return p && *p == '1'; }(); return on; }
} // namespace

void terrainJobsFinish() { finishBuild(); }

// RL-NX (Stage174): the game is about to free the heap block of p. Rows are finished only when the block holds something they
// read or write: a level's cells, the vertices, the list of run tables or a run table. The game frees small blocks all the time
// in a mission, and finishing every row each time put 72% of them back on the game thread.
void terrainJobsBlockFreed(u32 p) {
    if (!s_begin.load(std::memory_order_acquire)) return;
    const u8* head = nativeSpan(p - 0x20u, 0x20u, false); // the block's header: +8 its size
    const u32 from = p - 0x20u, size = head ? ld32be(head + 8) : 0;
    const auto holds = [&](u32 a, u32 n) { return a < from + size && a + n > from; };
    bool needed = size < 0x20u || size > 0x10000000u || from + size < from; // not a header as expected: be safe
    needed = needed || holds(kGuestRamBase + u32(s_target - g_ram), s_bytes);
    for (s32 i = 0; i <= s_env.lastLevel && !needed; ++i)
        needed = holds(kGuestRamBase + u32(s_env.ring[i].cells - g_ram), s_env.ring[i].bytes);
    needed = needed || (s_waveOpen && holds(s_env.wave.guest, s_env.wave.bytes)); // RL-NX (Stage180)
    // a row reads the tables from one below its z to two above it (smoothShades: z0 - step .. z1 + step)
    const u32 list = s_env.tables + (u32(s_zMin - 1) << 2), n = u32(s_zMax - s_zMin + 4);
    needed = needed || holds(list, n * 4u);
    if (!needed) {
        const u8* at = nativeSpan(list, n * 4u, false);
        if (!at) needed = true;
        for (u32 i = 0; i < n && !needed; ++i) needed = holds(ld32be(at + 4u * i), 1u);
    }
    if (needed) finishBuild();
}

// RL-NX (Stage174): R2_TERRAIN_VERIFY=2: at the last moment a row may be built, build all of them once more and compare. A
// difference means the game changed something they read (or their vertices) in between.
static void verifyLate() {
    static const bool on = [] { const char* p = std::getenv("R2_TERRAIN_VERIFY"); return p && *p == '2'; }();
    static u32 builds = 0, rows = 0, bad = 0;
    if (!on || !s_begin.load(std::memory_order_acquire)) return;
    finishBuild();
    static std::vector<u8> again;
    again.assign(s_bytes + 64, 0xEE);
    for (u32 i = 0; i < s_rowCount; ++i) {
        const Row& r = s_rows[i];
        buildRow(s_env, r, again.data() + r.offset);
        ++rows;
        if (memcmp(again.data() + r.offset, s_target + r.offset, r.bytes) != 0 && ++bad <= 20)
            logf("terrain", "late check: row %u level %d z %d differs", i, r.level, r.z);
    }
    if (++builds % 200 == 0) logf("terrain", "late check: %u builds, %u rows, %u differ", builds, rows, bad);
}

// 7FCC163C: the detail rings move next
void hle_HeightTerrainFrame173(Ctx& c) {
    verifyLate();
    terrainJobsFinish();
    f_7FCC163C_orig(c);
}

// 7FCBF5B4: record the row instead of building it
void hle_HeightTerrainRow173(Ctx& c) {
    if (!s_recording) { f_7FCBF5B4_orig(c); return; }
    if (s_refused) return;
    const u32 count = c.r[10], fn = c.r[3], along = c.r[4], between = c.r[5];
    // RL-NX (Stage180): the second of each pair is the swaying ground
    const bool swayLast = fn == 0x7FCC26A8u && along == 0x7FCC3BC4u && between == along;
    const bool swayBlended = fn == 0x7FCC28F0u && along == 0x7FCC3D88u && between == 0x7FCC4748u;
    const bool last = swayLast || (fn == 0x7FCC233Cu && along == 0x7FCC33C4u && between == along);
    const bool blended = swayBlended || (fn == 0x7FCC23F0u && along == 0x7FCC3494u && between == 0x7FCC37DCu);
    const s32 level = s32(c.r[6]), step = s32(c.r[7]);
    const u8* spans = nativeSpan(c.r[8], count * 4u, false);
    s_refused = true;
#if defined(RL_NX_PCTEST) // RL-NX (Stage180): which check gives a row back to the game
    const auto refuse = [&](const char* why) {
        static u32 seen = 0;
        if (++seen % 100 != 1) return;
        const auto w = [](u32 o) { return rd32(kState + o); };
        logf("terrain", "refused %u: %s; fn %08X along %08X between %08X level %d of %d step %d count %u spans %u-%u %u-%u; wave %08X %08X %08X phase %u", seen, why, fn, along,
             between, level, s_env.lastLevel, step, count, spans ? ld32be(spans) : 0, spans ? ld32be(spans + 4) : 0, spans && count > 2 ? ld32be(spans + 8) : 0,
             spans && count > 2 ? ld32be(spans + 12) : 0, w(0x74), w(0x78), w(0x7C), w(0x370));
    };
#else
    const auto refuse = [](const char*) {};
#endif
    if (count < 2 || count > kMaxSpans || (count & 1) || !(last || blended) || level < 0 || level > s_env.lastLevel || last != (level == s_env.lastLevel) ||
        step != (16 << level) || step > 128 || 7 - (s_env.lastLevel - level) != 4 + level || !spans || s_rowCount >= kMaxRows) return refuse("shape");
    if ((swayLast || swayBlended) && !s_waveOpen && !openWave()) return refuse("wave table");
    Row& r = s_rows[s_rowCount];
    u32 perLine = 0;
    for (u32 i = 0; i < count; ++i) r.spans[i] = ld32be(spans + 4 * i);
    for (u32 i = 0; i < count; i += 2) {
        // RL-NX (Stage180): signed: past the map's edge the first columns are negative (Kothlis), and the rings wrap there as well
        const s32 from = s32(r.spans[i]), to = s32(r.spans[i + 1]);
        if (from < -4096 || to < from || to > 4096 || (i && from <= s32(r.spans[i - 1]))) return refuse("span order");
        const u32 n = (((r.spans[i + 1] + 1u - r.spans[i]) << 7) >> (level + 4)) + 1u;
        if (!last && !(n & 1u)) return refuse("odd length");
        perLine += n;
    }
    r.level = level;
    r.step = step;
    r.z = s32(c.r[9]);
    s_zMin = s_rowCount ? std::min(s_zMin, r.z) : r.z; // RL-NX (Stage174)
    s_zMax = s_rowCount ? std::max(s_zMax, r.z) : r.z;
    r.count = s32(count);
    r.near2 = bflt(d2s(c.f[1]));
    r.invRange = bflt(d2s(c.f[2]));
    r.last = last;
    r.sways = swayLast || swayBlended;
    r.offset = s_bytes;
    r.bytes = perLine * u32(128 / step + 1) * kRowBytes;
    s_bytes += r.bytes;
    ++s_rowCount;
    s_refused = false;
}

// RL-NX (Stage175): HeightTerrainBuild drops the rest of a detail level when its vertices do not fit (hle_game.cpp,
// allocTerrainVertices): the level's end pointer [state + 0x358 + 4 * level] moves back. Counted here, one writer (the game thread).
std::atomic<u64> s_dropped[4]{}; // builds that dropped rows, row records dropped, most vertices in a build, builds
struct DropCheck {
    u32 end[kMaxLevels];
    s32 last;
    DropCheck() : last(std::min(s32(rd32(kState + 0x18u)), s32(kMaxLevels) - 1)) { for (s32 i = 0; i <= last; ++i) end[i] = rd32(kState + 0x358u + 4u * u32(i)); }
    void done(u32 vertices) const {
        const auto add = [](std::atomic<u64>& v, u64 n) { v.store(v.load(std::memory_order_relaxed) + n, std::memory_order_relaxed); };
        u32 lost = 0;
        for (s32 i = 0; i <= last; ++i) lost += (end[i] - rd32(kState + 0x358u + 4u * u32(i))) / 86u;
        add(s_dropped[0], lost != 0);
        add(s_dropped[1], lost);
        add(s_dropped[3], 1);
        if (vertices > s_dropped[2].load(std::memory_order_relaxed)) s_dropped[2].store(vertices, std::memory_order_relaxed);
    }
};

// 7FCC0284. Its own loop still runs (it numbers the vertices for the tile lists); only the rows are recorded.
void hle_HeightTerrainBuild173(Ctx& c) {
    terrainJobsFinish();
    const u32 buffer = rd32(kState + 0x10u), room = rd32(kState + 0x0Cu) * kRowBytes;
    const u32 at = buffer - kGuestRamBase;
    if (!wanted() || verifying() || g_trace || at >= kGuestRamSize || room > kGuestRamSize - at || !gxNativeFifoReady() || !openEnv()) {
        const bool check = verifying() && at < kGuestRamSize && openEnv();
        const Ctx entry = c;
        if (check) { // record, then build it the game's way, then compare (R2_TERRAIN_VERIFY=1)
            s_recording = true, s_refused = s_waveOpen = false, s_rowCount = s_bytes = 0;
            f_7FCC0284_orig(c);
            s_recording = false;
            c = entry;
        }
        f_7FCC0284_orig(c);
        if (check) {
            static u32 builds = 0, rows = 0, badRows = 0, refused = 0;
            ++builds;
            refused += s_refused;
            static std::vector<u8> mine;
            mine.assign(s_bytes + 64, 0xEE);
            if (!s_refused) for (u32 i = 0; i < s_rowCount; ++i) {
                const Row& r = s_rows[i];
                buildRow(s_env, r, mine.data() + r.offset);
                ++rows;
                u32 k = 0;
                while (k < r.bytes && mine[r.offset + k] == g_ram[at + r.offset + k]) ++k;
                if (k == r.bytes) continue;
                if (++badRows <= 20)
                    logf("terrain", "row %u level %d z %d spans %d: byte %u of %u (vertex %u + %u): %02X, not %02X", i, r.level, r.z, r.count, k,
                         r.bytes, k / 11, k % 11, mine[r.offset + k], g_ram[at + r.offset + k]);
            }
            if (mine[s_bytes] != 0xEE) logf("terrain", "wrote past the last row");
            if (builds % 100 == 0) logf("terrain", "verified %u builds, %u rows, %u differ, %u refused; last %u rows %u bytes", builds, rows, badRows, refused, s_rowCount, s_bytes);
        }
        return;
    }
    const Ctx entry = c;
    const DropCheck drops; // RL-NX (Stage175)
    s_recording = true, s_refused = s_waveOpen = false, s_rowCount = s_bytes = 0;
    f_7FCC0284_orig(c);
    s_recording = false;
    drops.done(s_bytes / kRowBytes);
    if (s_refused || s_bytes > room) { // nothing was drawn yet: build it the game's way
        s_stats[5].fetch_add(1, std::memory_order_relaxed);
        c = entry;
        f_7FCC0284_orig(c);
        return;
    }
    if (!s_rowCount) return;
    gxGuardMemory(at, s_bytes); // the graphics thread may still read last frame's vertices here
    s_target = g_ram + at;
    s_done.store(0, std::memory_order_relaxed);
    s_end.store(reinterpret_cast<uintptr_t>(s_target) + s_bytes, std::memory_order_relaxed);
    const u64 build = (s_ticket.load(std::memory_order_relaxed) >> 32) + 1u;
    s_ticket.store((build << 32) | (u64(s_rowCount) << 16), std::memory_order_seq_cst);
    s_begin.store(reinterpret_cast<uintptr_t>(s_target), std::memory_order_seq_cst); // after the ticket: who sees it sees this build's rows
    s_stats[0].fetch_add(1, std::memory_order_relaxed);
    s_stats[1].fetch_add(s_rowCount, std::memory_order_relaxed);
    s_stats[2].fetch_add(s_bytes / kRowBytes, std::memory_order_relaxed);
#ifdef __SWITCH__
    if (!s_started) {
        s_started = true;
        ueventCreate(&s_work, true);
        rlnxTerrainThread(workerLoop); // none: the threads that wait build the rows
    }
    if (s_sleeping.load(std::memory_order_seq_cst)) ueventSignal(&s_work);
#endif
}
} // namespace rt

// The graphics thread is about to read [data, data + size) of guest memory.
extern "C" void rlnxTerrainWait(const void* data, size_t size) {
    const uintptr_t begin = rt::s_begin.load(std::memory_order_acquire);
    if (!begin) return;
    const uintptr_t a = reinterpret_cast<uintptr_t>(data);
    if (a < rt::s_end.load(std::memory_order_relaxed) && a + size > begin) rt::waitRows();
}
extern "C" void rlnxTerrainDropped(uint64_t* out) { // RL-NX (Stage175): [pm-175t]
    for (int i = 0; i < 4; ++i) out[i] = rt::s_dropped[i].load(std::memory_order_relaxed);
}
extern "C" void rlnxTerrainJobTotals(uint64_t* out) { // [pm-173]
    for (int i = 0; i < 6; ++i) out[i] = rt::s_stats[i].load(std::memory_order_relaxed);
}
extern "C" void rlnxTerrainStop(void) { // before the worker is joined
#ifdef __SWITCH__
    rt::s_stop.store(true, std::memory_order_release);
    if (rt::s_started) ueventSignal(&rt::s_work);
#endif
}
