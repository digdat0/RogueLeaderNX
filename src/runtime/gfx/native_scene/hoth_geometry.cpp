// RL-NX (Stage88/89): Pure Hoth 4-LOD tile vertex+index geometry builder.
#include "hoth_geometry.hpp"

namespace rt::native_scene {
namespace {
inline void push_be32(std::vector<uint8_t>& out, uint32_t v) {
  out.push_back(static_cast<uint8_t>(v >> 24));
  out.push_back(static_cast<uint8_t>(v >> 16));
  out.push_back(static_cast<uint8_t>(v >> 8));
  out.push_back(static_cast<uint8_t>(v));
}
} // namespace

bool append_hoth_tile_indices(uint8_t lod, uint32_t vertexBase, std::vector<uint16_t>& outIndices) noexcept {
  if (lod >= kHothLodLayouts.size()) return false;
  const auto& layout = kHothLodLayouts[lod];
  if (vertexBase + layout.verticesPerTile > 65535u) return false;

  const size_t startSize = outIndices.size();
  outIndices.reserve(startSize + layout.indicesPerTile);

  for (uint32_t s = 0; s < layout.strips; ++s) {
    const uint32_t stripBase = vertexBase + s * layout.vertsPerStrip;
    for (uint32_t v = 2; v < layout.vertsPerStrip; ++v) {
      if ((v & 1u) != 0u) {
        outIndices.push_back(static_cast<uint16_t>(stripBase + v - 1u));
        outIndices.push_back(static_cast<uint16_t>(stripBase + v - 2u));
        outIndices.push_back(static_cast<uint16_t>(stripBase + v));
      } else {
        outIndices.push_back(static_cast<uint16_t>(stripBase + v - 2u));
        outIndices.push_back(static_cast<uint16_t>(stripBase + v - 1u));
        outIndices.push_back(static_cast<uint16_t>(stripBase + v));
      }
    }
  }
  return true;
}

bool append_hoth_tile_geometry(uint8_t lod, uint16_t startIdx, uint16_t rowStride,
                               std::vector<uint8_t>& outVertices,
                               std::vector<uint16_t>& outIndices) noexcept {
  if (lod >= kHothLodLayouts.size()) return false;
  if ((outVertices.size() & 7u) != 0u) return false;
  const uint32_t vertexBase = static_cast<uint32_t>(outVertices.size() / 8u);
  const auto& layout = kHothLodLayouts[lod];
  if (vertexBase + layout.verticesPerTile > 65535u) return false;

  if (!append_hoth_tile_indices(lod, vertexBase, outIndices)) return false;

  outVertices.reserve(outVertices.size() + size_t(layout.verticesPerTile) * 8u);
  // Exact 32-bit packed PPC arithmetic from 7FCC20A4/21B4/2264/22E4:
  uint32_t r3 = (uint32_t(startIdx) << 16) | uint32_t(startIdx);
  const uint32_t r4 = (uint32_t(rowStride) << 16) | uint32_t(rowStride);
  constexpr uint32_t r10 = 0x00010001u;
  const uint32_t pairsPerStrip = layout.vertsPerStrip / 2u;

  for (uint32_t s = 0; s < layout.strips; ++s) {
    uint32_t r6 = r3;
    uint32_t r7 = r3 + r4;
    for (uint32_t p = 0; p < pairsPerStrip; ++p) {
      push_be32(outVertices, r6);
      push_be32(outVertices, r6);
      push_be32(outVertices, r7);
      push_be32(outVertices, r7);
      r6 += r10;
      r7 += r10;
    }
    r3 += r4;
  }
  return true;
}

} // namespace rt::native_scene
