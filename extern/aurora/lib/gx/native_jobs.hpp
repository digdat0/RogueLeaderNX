// RL-NX (Stage73): In-process typed closures, never GX bytes or opcode decoding.
#pragma once
#include <array>
#include <exception>
#include <bit>
#include <cstdint>
#include <cstring>
#include <span>
#include <type_traits>
namespace aurora::gx::fifo {
// RL-NX (Stage106): Inline native queue state eliminates ~100k cross-TU calls/frame on Core 2 gx_bridge.
namespace detail {
extern uint8_t* sBufferData;
extern uint32_t sBufferSize;
extern uint32_t sBufferCapacity;
extern bool sNativeQueueFast;
extern uint32_t sNextPublishOffset;
extern uint64_t sNativeQueued;
extern thread_local bool sNativeOwner;
} // namespace detail
void publish() noexcept;
uint8_t* reserve_native_slow(uint32_t size);

// RL-NX: Captures are copied values; variable vertex/XF/debug payloads are owned until completion.
struct NativeJob {
  void (*run)(const uint8_t*,const uint8_t*,const uint8_t*);
  uint32_t bytes, captureBytes, firstBytes, secondBytes;
};
static_assert(sizeof(NativeJob)==24);
inline bool native_queue_enabled() noexcept { return detail::sNativeQueueFast && !detail::sNativeOwner; }
inline bool native_owner() noexcept { return detail::sNativeOwner; }
inline uint8_t* reserve_native(uint32_t size) {
  const uint32_t offset = detail::sBufferSize;
  if (uint64_t(offset) + size <= 8u * 1024u * 1024u && size <= detail::sBufferCapacity - offset) [[likely]] {
    detail::sBufferSize = offset + size;
    return detail::sBufferData + offset;
  }
  return reserve_native_slow(size);
}
inline void commit_native() noexcept {
  ++detail::sNativeQueued;
  if (detail::sBufferSize >= detail::sNextPublishOffset) [[unlikely]] publish();
}
template<class F> void submit_native(F fn,std::span<const uint8_t> first={},std::span<const uint8_t> second={}) {
  static_assert(std::is_trivially_copyable_v<F>);
  if(!native_queue_enabled()){fn(first.data(),second.data());return;}
  const uint64_t total=(sizeof(NativeJob)+sizeof(F)+uint64_t(first.size())+second.size()+7)&~uint64_t(7);
  // RL-NX: reserve validates the full64-bit size before a narrowing conversion.
  if(total>8u*1024u*1024u)std::terminate();
  auto* dst=reserve_native(uint32_t(total));
  const NativeJob job{+[](const uint8_t* capture,const uint8_t* a,const uint8_t* b){
    std::array<std::byte,sizeof(F)> copy;std::memcpy(copy.data(),capture,sizeof(F));
    std::bit_cast<F>(copy)(a,b);
  },uint32_t(total),sizeof(F),uint32_t(first.size()),uint32_t(second.size())};
  std::memcpy(dst,&job,sizeof(job));std::memcpy(dst+sizeof(job),&fn,sizeof(fn));
  auto* payload=dst+sizeof(job)+sizeof(fn);
  if(!first.empty())std::memcpy(payload,first.data(),first.size());
  if(!second.empty())std::memcpy(payload+first.size(),second.data(),second.size());
  commit_native(); // RL-NX: publication happens only after capture and both payloads are immutable.
}
} // namespace aurora::gx::fifo
