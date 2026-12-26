// RL-NX (Stage186): neighbouring model pieces with the same material as one draw.
//
// A soldier or a building is dozens of display lists of 30-60 vertices. In a heavy Hoth frame 70% of them follow a piece with the
// same material and textures and differ only in their matrices and in where their vertex arrays start; each still cost a uniform
// block, a draw packet and a draw. Such a run is now one draw: its shader version reads the changing values from a record per
// piece. The order of the triangles stays the same, so the picture does too.
//
// Storage layout of one draw, in words:
//   records: kWords words per piece (below)
//   table:   one word per four vertex numbers = word offset of the piece's record. Every piece starts at a multiple of four.
// DrawImmediateData::tileRecords = word offset of the table.
#pragma once
#include <cstdint>
namespace rlnx::pieces {
constexpr uint32_t kMatrices = 0;   // 31 pool word offsets, in the order of Uniform::mtx_idx
constexpr uint32_t kArrays = 31;    // 12 array starts in bytes (DrawImmediateData::arrayStart)
constexpr uint32_t kVertices = 43;  // start of the piece's vertices in the vertex buffer, in bytes
constexpr uint32_t kFirst = 44;     // number of the piece's first vertex
constexpr uint32_t kWords = 45;
constexpr uint32_t kMaxPieces = 512, kMaxVertices = 65532;
struct Record { uint32_t w[kWords]; };
} // namespace rlnx::pieces
