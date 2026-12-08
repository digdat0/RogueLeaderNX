#pragma once

#include "../internal.hpp"

#include "native_jobs.hpp" // RL-NX: Stage73 typed preparation jobs.
#include "native_translator.hpp" // RL-NX: Stage71 direct-path invariant.
#include "prepared_state.hpp" // RL-NX: Stage69 input-plan records.
#include "decoded_stream.hpp" // RL-NX: Stage 67 typed records.
#include <cstring>
#include <functional>  // RL-NX (Stage 7): end_frame_async

namespace aurora::gx::fifo {

namespace detail {
extern uint8_t* sBufferData;
extern uint32_t sBufferSize;
extern uint32_t sBufferCapacity;
extern uint32_t sDecodedBpAt; // RL-NX: Stage 67 producer-only unpublished run.
extern uint16_t sDecodedBpCount;
extern bool sInDisplayList;
extern uint8_t* sDlBuffer;
extern uint32_t sDlSize;
extern uint32_t sDlWritePos;
} // namespace detail

enum class ProcessingMode : uint8_t {
  // Process FIFO synchronously at drain()
  Drain,
  // Process FIFO synchronously at publish() (useful for profiling)
  Inline,
  // Process FIFO asynchronously on a worker thread; drain() synchronizes
  Thread
};
ProcessingMode processing_mode() noexcept;

void init(ProcessingMode mode = ProcessingMode::Thread);
void shutdown();

void begin_frame() noexcept;
void end_frame() noexcept;
// RL-NX (Stage 7): frame overlap (fifo.cpp). set_frame_inactive ends the producer's frame without draining;
// end_frame_async queues `work` to run on the FIFO thread after the frame's commands and gives the producer a
// fresh buffer for the next frame (Thread mode only).
void set_frame_inactive() noexcept;
void end_frame_async(std::function<void()> work);

// Out-of-line slow path: grows internal buffer then appends data
void write_data_grow(const void* data, uint32_t length);
// RL-NX: Stage 67 these records share FIFO byte ownership, publication and frame boundaries.
// They never execute on the producer and are never recorded into public display lists.
bool decoded_on() noexcept;
// RL-NX: Stage 67 bridge-resolved values, no GX opcode/value encode/decode round trip.
bool write_decoded_bp(uint32_t value);
bool write_decoded_cp(uint8_t reg,uint32_t value);
bool write_decoded_xf(uint16_t addr,uint32_t count,const uint8_t* words);
bool write_prepared_draw(const uint8_t*,uint32_t,const rlnx::gxprep::InputPlan&); // RL-NX: Stage69.
bool write_decoded_gx(const uint8_t* data,uint32_t size);
bool write_decoded_array(uint32_t slot,const void* data,uint32_t size,bool le);
// RL-NX: Stage 67 raw writers avoid an out-of-line call when no native run is open.
inline void close_decoded() noexcept {
  if(detail::sDecodedBpAt!=~0u) {detail::sDecodedBpAt=~0u;detail::sDecodedBpCount=0;}
}


inline void write_data(const void* data, const uint32_t length) {
  if(native::active()&&!detail::sInDisplayList)native::violation(false); // RL-NX: Stage71.
  close_decoded(); // RL-NX: Stage 67 no record may extend across a raw command.
  if (!detail::sInDisplayList)
    LIKELY {
      if (length <= detail::sBufferCapacity - detail::sBufferSize)
        LIKELY {
          std::memcpy(detail::sBufferData + detail::sBufferSize, data, length);
          detail::sBufferSize += length;
          return;
        }
      write_data_grow(data, length);
    }
  else if (length <= detail::sDlSize - detail::sDlWritePos) {
    std::memcpy(detail::sDlBuffer + detail::sDlWritePos, data, length);
    detail::sDlWritePos += length;
  }
}

inline void write_u8(const uint8_t val) {
  if(native::active()&&!detail::sInDisplayList)native::violation(false); // RL-NX: Stage71.
  close_decoded(); // RL-NX: Stage 67.
  if (!detail::sInDisplayList)
    LIKELY {
      if (detail::sBufferSize < detail::sBufferCapacity)
        LIKELY {
          detail::sBufferData[detail::sBufferSize++] = val;
          return;
        }
      write_data_grow(&val, 1);
    }
  else if (detail::sDlWritePos < detail::sDlSize) {
    detail::sDlBuffer[detail::sDlWritePos++] = val;
  }
}

inline void write_u16(const uint16_t val) {
  const auto out = bswap(val);
  write_data(&out, sizeof(out));
}

inline void write_u32(const uint32_t val) {
  const auto out = bswap(val);
  write_data(&out, sizeof(out));
}

inline void write_u64(const uint64_t val) {
  const auto out = bswap(val);
  write_data(&out, sizeof(out));
}

inline void write_f32(const float val) {
  const auto out = bswap(val);
  write_data(&out, sizeof(out));
}

// Overwrites an unpublished u32 previously written at the given offset.
void patch_u32(uint32_t offset, uint32_t val);

// Marks a complete draw and publishes when the configured draw batch is full.
void finish_draw() noexcept;

// Makes commands written so far available to the FIFO processor.
void publish() noexcept;

void notify_draw_done() noexcept; // RL-NX: Stage71 synchronous translated draw-done.
using DrawDoneCallback = void (*)();
DrawDoneCallback set_draw_done_callback(DrawDoneCallback callback) noexcept;

// Display list recording
void begin_display_list(uint8_t* buf, uint32_t size);
uint32_t end_display_list();
bool in_display_list();

// Ensure all buffered commands have been processed.
void drain();

// Internal buffer inspection
const uint8_t* get_buffer_data();
uint32_t get_buffer_size();
void clear_buffer();

} // namespace aurora::gx::fifo
