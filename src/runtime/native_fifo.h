// RL-NX: Stage 23. Native GX command packets built as whole arrays before ordered submission.
#pragma once
#include <array>
#include <cmath>
#include <cstdint>
#include <cstring>
namespace rt::native_fifo {
inline uint32_t load(const uint8_t* p){uint32_t v;std::memcpy(&v,p,4);return __builtin_bswap32(v);}
inline float real(uint32_t v){float f;std::memcpy(&f,&v,4);return f;}
inline uint32_t bits(float f){uint32_t v;std::memcpy(&v,&f,4);return v;}
template<unsigned N> struct Packet {
    std::array<uint8_t,N> bytes{};unsigned length=0;
    void byte(uint32_t v){bytes[length++]=uint8_t(v);}
    void half(uint32_t v){byte(v>>8);byte(v);}
    void word(uint32_t v){v=__builtin_bswap32(v);std::memcpy(bytes.data()+length,&v,4);length+=4;}
    void raw(const void* p,unsigned n){std::memcpy(bytes.data()+length,p,n);length+=n;}
    void cp(uint32_t reg,uint32_t value){byte(8);byte(reg);word(value);}
    void xf(uint32_t count,uint32_t address){byte(0x10);half(count-1);half(address);}
};
struct ObjectMatrix { Packet<147> packet;float f2,ps2; };
// RL-NX: The original reads all twelve matrix words before its first FIFO store.
inline ObjectMatrix objectMatrix(const uint8_t* matrix,double scale) {
    ObjectMatrix result{};float m[12];
    for(unsigned i=0;i<12;++i)m[i]=real(load(matrix+4*i));
    auto& p=result.packet;p.xf(12,0);p.raw(matrix,48);
    const float zero=float(scale-scale); // RL-NX: fmuls/fsubs round after reading the original double operand.
    p.xf(12,0x78);
    for(unsigned row=0;row<3;++row){for(unsigned col=0;col<3;++col)p.word(bits(m[row*4+col]));p.word(bits(zero));}
    // RL-NX: ps_madd uses double fused operands followed by a single rounding.
    const float first=float(std::fma(double(m[4]),double(m[4]),double(float(m[0]*m[0]))));
    const float squares=float(std::fma(double(m[8]),double(m[8]),double(first)));
    float factor=float(1.0/std::sqrt(double(squares)));
    if(scale!=zero)factor=float(double(factor)*scale); // RL-NX: caller f1 need not already be single-precision.
    p.xf(9,0x400);
    for(unsigned row=0;row<3;++row)for(unsigned col=0;col<3;++col)p.word(bits(float(m[row*4+col]*factor)));
    result.f2=float(m[2]*factor);result.ps2=float(m[3]*factor);return result;
}
} // namespace rt::native_fifo
