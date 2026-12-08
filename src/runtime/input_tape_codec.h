// RL-NX: Stage 36 portable SI sample codec. Explicit bytes, never native struct padding.
#pragma once
#include <array>
#include <cstddef>
#include <cstdint>
namespace rt::input::tape {
constexpr std::size_t sampleBytes = 40, headerBytes = 96, maxSamples = 36000;
using Sample = std::array<uint8_t, sampleBytes>;
inline void put32(uint8_t* p, uint32_t n) {
    for (int i=0;i<4;++i) p[i]=uint8_t(n>>(i*8));
}
inline uint32_t get32(const uint8_t* p) {
    uint32_t n=0; for(int i=0;i<4;++i) n|=uint32_t(p[i])<<(i*8); return n;
}
inline uint32_t crc(const uint8_t* p, std::size_t n) {
    uint32_t c=~0u;
    while(n--) { c^=*p++; for(int i=0;i<8;++i)c=(c>>1)^(0xedb88320u & (0u-(c&1))); }
    return ~c;
}
template<class Pad> inline void encodePad(uint8_t* p, const Pad& v) {
    p[0]=v.connected?1:0; p[1]=uint8_t(v.buttons); p[2]=uint8_t(v.buttons>>8);
    p[3]=v.stickX; p[4]=v.stickY; p[5]=v.substickX; p[6]=v.substickY;
    p[7]=v.triggerL; p[8]=v.triggerR;
}
template<class Pad> inline void decodePad(const uint8_t* p, Pad& v) {
    v.connected=p[0]!=0; v.buttons=uint16_t(p[1])|(uint16_t(p[2])<<8);
    v.stickX=p[3]; v.stickY=p[4]; v.substickX=p[5]; v.substickY=p[6];
    v.triggerL=p[7]; v.triggerR=p[8];
}
inline bool valid(const uint8_t* h, std::size_t length, const uint8_t* payload) {
    const uint8_t magic[8]={'R','L','N','X','I','N','P',1};
    for(int i=0;i<8;++i) if(h[i]!=magic[i])return false;
    const auto count=get32(h+12);
    if(get32(h+8)!=sampleBytes || !count || count>maxSamples ||
       length!=headerBytes+std::size_t(count)*sampleBytes || get32(h+20)!=0x47535745u)return false;
    if(get32(h+16)!=crc(payload,std::size_t(count)*sampleBytes))return false;
    for(uint32_t i=0;i<count;++i) {
        const auto* s=payload+i*sampleBytes;
        const auto hz=get32(s+36); if(hz<1000 || hz>240000)return false;
        for(int p=0;p<4;++p) if(s[p*9]>1)return false;
    }
    return true;
}
}
