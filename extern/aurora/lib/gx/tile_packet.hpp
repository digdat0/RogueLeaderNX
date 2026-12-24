// RL-NX (Stage173): terrain tiles as one packet instead of triangle strips. Core 1 writes it into the FIFO under an opcode
// no game uses, Core 2 checks it and Core 0 draws each group (one texture) with one indexed draw. A tile record is
// what the vertex shader reads: the texture matrix translations, and the first index and row step of the tile's square of
// vertices. The index buffer names tile, row and column, so no vertex data is written.
// Every stage can expand() a packet back into the exact commands the game sends and use the ordinary path.
#pragma once
#include <cstdint>
#include <cstring>

namespace rlnx::tiles {
constexpr uint8_t kOpcode = 0x71;      // free in the GameCube's command set
constexpr uint32_t kMaxTiles = 256;    // a vertex index has 8 bits for the tile
constexpr uint32_t kMaxGroups = 255;

struct Header {
    uint8_t op, groups;
    uint16_t tiles;
    uint32_t xfReg;      // XF address of the texture matrix
    uint32_t one, zero;  // the bits the game writes for 1 and 0 (it reads them from its own constants)
};
struct Group {
    uint32_t bp;     // BP command that selects the texture, 0: keep the current one
    uint32_t count;  // tiles
};
struct Tile {
    uint32_t tx, ty;  // float bits: translations of matrix rows 0 and 1
    uint16_t first, step;
    uint32_t kind;    // 0..3: 1, 2, 4 or 8 squares per side
};
static_assert(sizeof(Header) == 16 && sizeof(Group) == 8 && sizeof(Tile) == 16);
// What Core 2 hands to Core 0: the header, one Texture per group (the first group's is already in the state) and the tiles.
struct Texture {
    uint32_t count, bp;                              // tiles; the BP command
    uint32_t width, height, format, tlut, id, version;  // as native::texture()
    uint64_t data;
    uint8_t map, mips, present, pad[5];              // present 0: the slot's texture did not change
};
static_assert(sizeof(Texture) == 48);
constexpr uint32_t kMaxPrepared = 16u + kMaxGroups * 48u + kMaxTiles * 16u;

constexpr uint32_t bytes(uint32_t groups, uint32_t tiles) { return 16u + 8u * groups + 16u * tiles; }
// length from the first four bytes
inline uint32_t bytes(const uint8_t* p) {
    uint16_t n;
    std::memcpy(&n, p + 2, 2);
    return bytes(p[1], n);
}
inline uint32_t side(uint32_t kind) { return 1u << kind; }
inline uint32_t vertices(uint32_t kind) { return side(kind) * 2u * (side(kind) + 1u); }     // of the strips
inline uint32_t index_count(uint32_t kind) { return 6u * side(kind) * side(kind); }
// highest vertex index the tile reads; above 0xFFFF the game's 16-bit sums wrap and the packet is not used
inline uint32_t max_index(const Tile& t) { return t.first + side(t.kind) * (uint32_t(t.step) + 1u); }

inline uint8_t* put32(uint8_t* p, uint32_t v) {
    v = __builtin_bswap32(v);
    std::memcpy(p, &v, 4);
    return p + 4;
}
// The XF command for one tile's two matrix rows.
constexpr uint32_t kMatrixBytes = 37;
inline uint8_t* write_matrix(uint8_t* p, const Header& h, const Tile& t) {
    *p++ = 0x10;
    p = put32(p, 0x70000u | h.xfReg);
    p = put32(put32(put32(put32(p, h.one), h.zero), h.zero), t.tx);
    return put32(put32(put32(put32(p, h.zero), h.zero), h.one), t.ty);
}
// The tile's strips: four equal 16-bit indices per vertex.
inline uint32_t strip_bytes(uint32_t kind) { return side(kind) * 3u + vertices(kind) * 8u; }
inline uint8_t* write_strips(uint8_t* p, const Tile& t) {
    const uint32_t n = side(t.kind);
    for (uint32_t row = 0; row < n; ++row) {
        *p++ = 0x98; *p++ = 0; *p++ = uint8_t(2u * (n + 1u));
        for (uint32_t col = 0; col <= n; ++col)
            for (uint32_t k = 0; k < 2; ++k) {
                const uint32_t v = (uint32_t(t.first) + (row + k) * t.step + col) & 0xFFFFu;
                p = put32(put32(p, v * 0x10001u), v * 0x10001u);
            }
    }
    return p;
}
constexpr uint32_t kMaxExpanded = 5u + kMatrixBytes + 8u * 3u + 144u * 8u;  // one tile
// Calls out(bytes, length) with whole commands: per tile the texture command (when it changes), the matrix and the strips.
template <class F>
inline void expand(const uint8_t* packet, F&& out) {
    Header h;
    std::memcpy(&h, packet, sizeof h);
    const uint8_t* g = packet + sizeof h;
    const uint8_t* t = g + sizeof(Group) * h.groups;
    uint8_t buf[kMaxExpanded];
    for (uint32_t i = 0; i < h.groups; ++i, g += sizeof(Group)) {
        Group group;
        std::memcpy(&group, g, sizeof group);
        for (uint32_t k = 0; k < group.count; ++k, t += sizeof(Tile)) {
            Tile tile;
            std::memcpy(&tile, t, sizeof tile);
            uint8_t* p = buf;
            if (!k && group.bp) { *p++ = 0x61; p = put32(p, group.bp); }
            p = write_matrix(p, h, tile);
            p = write_strips(p, tile);
            out(static_cast<const uint8_t*>(buf), uint32_t(p - buf));
        }
    }
}
// Indices of one tile, triangle by triangle as the strips give them: tile << 8 | row << 4 | column.
inline uint16_t* write_indices(uint16_t* dst, uint32_t tile, uint32_t kind) {
    const uint32_t n = side(kind);
    for (uint32_t row = 0; row < n; ++row) {
        const uint32_t base = (tile << 8) | (row << 4);
        for (uint32_t col = 0; col < n; ++col, dst += 6) {
            const uint32_t a = base + col, b = a + 16u, c = a + 1u, d = b + 1u;  // strip vertices 2c, 2c+1, 2c+2, 2c+3
            dst[0] = uint16_t(a); dst[1] = uint16_t(b); dst[2] = uint16_t(c);
            dst[3] = uint16_t(c); dst[4] = uint16_t(b); dst[5] = uint16_t(d);
        }
    }
    return dst;
}
}  // namespace rlnx::tiles
