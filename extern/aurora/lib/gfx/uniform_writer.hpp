// RL-NX: Bounded synchronous serialization into an already reserved frame allocation.
#pragma once
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>

namespace aurora::gfx {
class UniformWriter {
  uint8_t* m_data;
  size_t m_capacity;
  size_t m_length = 0;
public:
  UniformWriter(uint8_t* data, size_t capacity) noexcept : m_data(data), m_capacity(capacity) {}
  // RL-NX: Preserve serializer reserve semantics without allocation, clearing, or ownership checks.
  void reserve_extra(size_t bytes) const noexcept { if (bytes > m_capacity - m_length) std::abort(); }
  // RL-NX (Stage106): Direct-write allocation avoids temporary stack buffers + double memcpy in fill_uniform_state.
  uint8_t* alloc(size_t bytes) noexcept {
    reserve_extra(bytes);
    uint8_t* p = m_data + m_length;
    m_length += bytes;
    return p;
  }
  // RL-NX (Stage135): fill_uniform_state calls reserve_extra(info.uniformSize) once upfront;
  // omit redundant per-append bounds branches across 15-30 writes/draw.
  __attribute__((always_inline)) void append(const void* data, size_t bytes) noexcept {
    std::memcpy(m_data + m_length, data, bytes);
    m_length += bytes;
  }
  template<typename T> __attribute__((always_inline)) void append(const T& value) noexcept {
    std::memcpy(m_data + m_length, &value, sizeof(T));
    m_length += sizeof(T);
  }
  size_t size() const noexcept { return m_length; }
};
} // namespace aurora::gfx
