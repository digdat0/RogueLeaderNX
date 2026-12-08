// RL-NX: Stage 67 process-local decoded transport shared by the producer, bridge and FIFO.
#pragma once
#include <cstdint>
#include <cstring>
#include <span>
#include <vector>
namespace rlnx::gxdecode {
inline constexpr uint8_t Opcode = 0x78;
enum class Kind : uint8_t { Bp, Cp, Xf, Draw, Array, InputPlan, PreparedDraw };
struct Header {
  uint8_t opcode = Opcode;
  Kind kind{};
  uint16_t count = 0;
  uint32_t arg = 0;
};
static_assert(sizeof(Header) == 8);
template<class T> T load(const uint8_t* p) { T v; std::memcpy(&v,p,sizeof(v)); return v; }
// RL-NX: Producer snapshot = native count/flags, native lengths[], original contiguous GX bytes.
// Only the length table is built in scratch memory. Payload is copied directly into the bridge ring.
inline constexpr uint32_t DlDepth=0x80000000u,DlEntry=0x40000000u,CountMask=0x3fffffffu;
template<class Command,class List> bool visit(std::span<const uint8_t> bytes,Command command,List list) {
  if(bytes.size()<4)return false;
  const auto flags=load<uint32_t>(bytes.data());const auto count=flags&CountMask;
  bytes=bytes.subspan(4);
  if(count>bytes.size()/4)return false;
  const auto table=bytes.first(count*4);bytes=bytes.subspan(count*4);
  // RL-NX: Validate every span before executing anything, including exact packet consumption.
  size_t total=0;
  for(uint32_t i=0;i<count;++i){auto n=load<uint32_t>(table.data()+i*4);if(!n||n>bytes.size()-total)return false;total+=n;}
  if(total!=bytes.size())return false;
  if(flags&DlEntry)list();
  for(uint32_t i=0;i<count;++i){auto n=load<uint32_t>(table.data()+i*4);command(bytes.data(),n,(flags&DlDepth)!=0);bytes=bytes.subspan(n);}
  return true;
}
} // namespace rlnx::gxdecode
