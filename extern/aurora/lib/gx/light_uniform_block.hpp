// RL-NX: Stage 64 FIFO-owned cache of the exact serialized light block.
#pragma once
#include <array>
#include <cstddef>
#include <cstring>
#include <type_traits>

namespace aurora::gx::detail {
template<class Light,std::size_t Count> class LightUniformBlock {
  static_assert(Count>0 && sizeof(std::array<Light,Count>)==sizeof(Light)*Count);
  // RL-NX: Raw bytes are a key, never a reconstructed Light object. Packed
  // values use normal typed assignment, including Aurora Vec4's byte-copy assignment.
  std::array<unsigned char,sizeof(Light)*Count> m_raw{};
  std::array<Light,Count> m_packed{};
  bool m_valid=false;
public:
  template<class NormalizeOne>
  const std::array<Light,Count>& get(const std::array<Light,Count>& raw,bool allowReuse,
                                    NormalizeOne normalize,bool& reused) {
    // RL-NX: Compare every input byte, including all colors, positions,
    // attenuation, signed zeros and NaN payloads. No guest/GPU pointer is cached.
    reused=allowReuse && m_valid && std::memcmp(m_raw.data(),raw.data(),sizeof(raw))==0;
    if(!reused){
      for(std::size_t i=0;i<Count;++i)m_packed[i]=normalize(raw[i],i);
      std::memcpy(m_raw.data(),raw.data(),sizeof(raw));
      m_valid=allowReuse;
    }
    return m_packed;
  }
};
} // namespace aurora::gx::detail
