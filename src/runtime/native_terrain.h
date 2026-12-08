// RL-NX: Stage 30. Five-plane array kernel, serial; rounding and signed-zero selection preserved.
#pragma once
#include <array>
#include <cmath>
#include <cstdint>
#include <cstring>
extern "C" void rlnxNativeTerrainSet(int);
extern "C" int rlnxNativeTerrainOn();
extern "C" void rlnxNativeTerrainTotals(uint64_t*,uint64_t*);
namespace rt {
struct Ctx;
bool tryNativeTerrainAdvance(Ctx&);
namespace native_terrain {
struct Planes {std::array<float,5> values;float firstBound,lastBound;};
inline bool advance(const uint8_t* state,unsigned left,unsigned right,Planes& out){
 for(unsigned i=0;i<5;++i){
  uint32_t a,b;std::memcpy(&a,state+0x25c+4*i,4);std::memcpy(&b,state+0x270+4*i,4);
  a=__builtin_bswap32(a);b=__builtin_bswap32(b);float x,y;std::memcpy(&x,&a,4);std::memcpy(&y,&b,4);
  if(!std::isfinite(x)||!std::isfinite(y))return false;
  out.values[i]=float(double(x)+double(y));if(!std::isfinite(out.values[i]))return false;
 }
 // RL-NX: cror combines GT|EQ for the first bound, LT|EQ for the last; keep equal signed zeros.
 out.firstBound=out.values[0];out.lastBound=out.values[4];
 for(unsigned i=1;i<left;++i)if(!(out.firstBound>=out.values[i]))out.firstBound=out.values[i];
 for(unsigned i=1;i<right;++i)if(!(out.lastBound<=out.values[4-i]))out.lastBound=out.values[4-i];
 return true;
}
} // namespace native_terrain
} // namespace rt
