// RL-NX (Stage139): bounded, allocation-free descriptor for consecutive GX strips.
// Only complete commands with a verified eight-byte CP stride may enter.
#pragma once
#include <cstdint>
#include <cstddef>

namespace rlnx::grid {
struct Run {
    unsigned rows=0, vertices=0, bytes=0;
};
inline bool shape(unsigned n) { return n==4 || n==6 || n==10 || n==18; }
inline Run scan(const uint8_t* p, size_t available) {
    Run r;
    while (r.rows<16 && available>=3 && p[0]==0x98 && !p[1] && shape(p[2])) {
        unsigned len=3+8*p[2];
        if (len>available) break;
        r.vertices+=p[2];
        r.bytes+=len;
        ++r.rows;
        p+=len;
        available-=len;
    }
    return r;
}
} // namespace rlnx::grid
