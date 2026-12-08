// RL-NX (Stage88/89): Pure Hoth 4-LOD tile vertex+index geometry builder.
// Matches the four emitter strip layouts and exact 8-byte big-endian vertex streams
// verified in code_037.cpp (7FCC20A4, 7FCC21B4, 7FCC2264, 7FCC22E4):
//   LOD 0 (7FCC20A4): 8 strips x 18 verts/strip = 144 verts, 128 tris (384 indices)
//   LOD 1 (7FCC21B4): 4 strips x 10 verts/strip =  40 verts,  32 tris ( 96 indices)
//   LOD 2 (7FCC2264): 2 strips x  6 verts/strip =  12 verts,   8 tris ( 24 indices)
//   LOD 3 (7FCC22E4): 1 strip  x  4 verts/strip =   4 verts,   2 tris (  6 indices)
#pragma once
#include <array>
#include <cstdint>
#include <vector>

namespace rt::native_scene {

struct HothLodLayout {
  uint8_t strips = 0;
  uint8_t vertsPerStrip = 0;
  uint16_t verticesPerTile = 0;
  uint16_t indicesPerTile = 0;
};

constexpr std::array<HothLodLayout, 4> kHothLodLayouts{{
    {8, 18, 144, 384}, // LOD 0: 8 x (18-2)*3 = 384
    {4, 10,  40,  96}, // LOD 1: 4 x (10-2)*3 =  96
    {2,  6,  12,  24}, // LOD 2: 2 x  (6-2)*3 =  24
    {1,  4,   4,   6}, // LOD 3: 1 x  (4-2)*3 =   6
}};

// RL-NX (Stage88): Append triangle indices for one Hoth tile at `lod` (0..3) starting at `vertexBase`.
bool append_hoth_tile_indices(uint8_t lod, uint32_t vertexBase, std::vector<uint16_t>& outIndices) noexcept;

// RL-NX (Stage89): Append exact 8-byte big-endian vertices ([idx,idx,idx,idx]) and triangle indices
// for one Hoth tile matching 7FCC20A4/7FCC21B4/7FCC2264/7FCC22E4 byte-for-byte.
bool append_hoth_tile_geometry(uint8_t lod, uint16_t startIdx, uint16_t rowStride,
                               std::vector<uint8_t>& outVertices,
                               std::vector<uint16_t>& outIndices) noexcept;

} // namespace rt::native_scene
