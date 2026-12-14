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
  uint64_t m_gen=0; // RL-NX (Stage118): Generation fast-path avoids 640B memcmp when lights are unchanged.
  bool m_valid=false;
public:
  template<class NormalizeOne>
  const std::array<Light,Count>& get(const std::array<Light,Count>& raw,bool allowReuse,
                                    NormalizeOne normalize,bool& reused,uint64_t gen=0) {
    // RL-NX (Stage118): Fast-path O(1) generation check when caller supplies non-zero lightsGen.
    reused=allowReuse && m_valid &&
           ((gen!=0 && m_gen==gen) || std::memcmp(m_raw.data(),raw.data(),sizeof(raw))==0);
    if(!reused){
      for(std::size_t i=0;i<Count;++i)m_packed[i]=normalize(raw[i],i);
      std::memcpy(m_raw.data(),raw.data(),sizeof(raw));
      m_gen=gen;
      m_valid=allowReuse;
    }
    return m_packed;
  }
};
} // namespace aurora::gx::detail
