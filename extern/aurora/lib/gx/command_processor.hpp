#pragma once

#include "../internal.hpp"

#include <cstdint>

namespace aurora::gx::fifo {

struct ProcessResult {
  uint32_t bytesProcessed;
  bool drawDone;
};

// Process GX FIFO commands until the next draw done event or end of buffer
ProcessResult process(const uint8_t* data, uint32_t size) noexcept;
void clear_draw_cache() noexcept;
#ifdef __SWITCH__
void flush_mtx_batch() noexcept; // RL-NX (Stage161c): exposed so viewport/scissor/EFB-copy flush open matrix batch.
#endif

} // namespace aurora::gx::fifo
