// RL-NX (Stage175): the largest vertex index of every indexed attribute, in one pass over a draw's vertices.
//
// The bridge has to send each vertex array far enough for the largest index a draw uses. It used to read every index with its
// own scalar loop (normals with three indices each: about 1.2 ms of Core 2 per heavy Hoth frame) and to remember results by
// address plus the first and last eight bytes, a guess about bytes it had not read. One table lookup per vertex picks up to
// eight indices at once; every byte is read, so the answer is always exact.
#pragma once
#include <algorithm>
#include <cstdint>
#include <cstring>
#if defined(__aarch64__) || defined(RL_NX_PC_NEON) || defined(RL_NX_PCTEST)
#include <arm_neon.h>
#define RLNX_INDEX_SCAN_NEON 1
#endif

namespace rlnx::idxscan {
constexpr unsigned kLanes = 8, kMaxRefs = 12; // InputPlan::refs

// Which bytes of a vertex are indices. Built once per vertex format.
struct Plan {
    alignas(16) uint8_t table[2][16]{}; // big-endian index -> 16-bit lane; 0xFF reads as 0
    uint8_t offset[2 * kLanes]{}, bytes[2 * kLanes]{}, ref[2 * kLanes]{};
    uint8_t lanes = 0;
    bool vector = false; // the whole vertex fits one 16-byte load
};

template <class Refs>
inline Plan makePlan(const Refs& refs, unsigned count, unsigned stride) {
    Plan p;
    memset(p.table, 0xFF, sizeof p.table);
    bool fits = stride != 0 && stride <= 16;
    for (unsigned r = 0; r < count; ++r)
        for (unsigned k = 0; k < refs[r].count; ++k) {
            if (p.lanes == 2 * kLanes) return Plan{}; // more than a vertex can hold: the caller scans it the slow way
            const unsigned o = refs[r].offset + k * refs[r].bytes, n = p.lanes++;
            p.offset[n] = uint8_t(o);
            p.bytes[n] = uint8_t(refs[r].bytes);
            p.ref[n] = uint8_t(r);
            if (o + refs[r].bytes > 16) { fits = false; continue; }
            uint8_t* const lane = p.table[n / kLanes] + 2 * (n % kLanes);
            if (refs[r].bytes == 1) lane[0] = uint8_t(o);
            else lane[0] = uint8_t(o + 1), lane[1] = uint8_t(o);
        }
    p.vector = fits && p.lanes != 0;
    return p;
}

// out[r] = the largest index of refs[r] over `count` vertices of `stride` bytes at p. Never reads outside them.
inline void scan(const Plan& plan, const uint8_t* p, uint32_t count, uint32_t stride, uint32_t* out) {
    for (unsigned n = 0; n < plan.lanes; ++n) out[plan.ref[n]] = 0;
    if (!count) return;
#ifdef RLNX_INDEX_SCAN_NEON
    if (plan.vector) {
        const uint32_t total = count * stride;
        uint8_t small[16]{};
        const uint8_t* q = p;
        // vertices whose 16-byte load stays inside the draw; the rest are read from its last 16 bytes
        uint32_t whole = 0;
        const uint8_t* tail;
        if (total >= 16) {
            whole = (total - 16) / stride + 1;
            tail = p + total - 16;
        } else {
            memcpy(small, p, total);
            tail = small;
        }
        uint16_t peak[2 * kLanes];
        for (unsigned half = 0; half * kLanes < plan.lanes; ++half) {
            const uint8x16_t table = vld1q_u8(plan.table[half]);
            uint16x8_t a = vdupq_n_u16(0), b = a;
            const auto lanes = [](const uint8_t* at, uint8x16_t t) { return vreinterpretq_u16_u8(vqtbl1q_u8(vld1q_u8(at), t)); };
            uint32_t i = 0;
            q = p;
            for (; i + 4 <= whole; i += 4, q += 4 * size_t(stride)) {
                a = vmaxq_u16(a, vmaxq_u16(lanes(q, table), lanes(q + stride, table)));
                b = vmaxq_u16(b, vmaxq_u16(lanes(q + 2 * size_t(stride), table), lanes(q + 3 * size_t(stride), table)));
            }
            for (; i < whole; ++i, q += stride) a = vmaxq_u16(a, lanes(q, table));
            const uint8x16_t last = vld1q_u8(tail);
            for (; i < count; ++i) {
                const uint32_t shift = i * stride - uint32_t(total >= 16 ? total - 16 : 0); // 0xFF stays 0xFF: saturating
                b = vmaxq_u16(b, vreinterpretq_u16_u8(vqtbl1q_u8(last, vqaddq_u8(table, vdupq_n_u8(uint8_t(shift))))));
            }
            vst1q_u16(peak + half * kLanes, vmaxq_u16(a, b));
        }
        for (unsigned n = 0; n < plan.lanes; ++n) out[plan.ref[n]] = std::max<uint32_t>(out[plan.ref[n]], peak[n]);
        return;
    }
#endif
    for (unsigned n = 0; n < plan.lanes; ++n) {
        const uint8_t* q = p + plan.offset[n];
        uint32_t m = 0;
        if (plan.bytes[n] == 1) for (uint32_t i = 0; i < count; ++i, q += stride) m = std::max<uint32_t>(m, q[0]);
        else for (uint32_t i = 0; i < count; ++i, q += stride) m = std::max<uint32_t>(m, uint32_t(q[0]) << 8 | q[1]);
        out[plan.ref[n]] = std::max(out[plan.ref[n]], m);
    }
}
} // namespace rlnx::idxscan
