// RL-NX: Stage 63 small BP state path. Only registers with no bridge-specific
// action qualify. All original FIFO bytes still go to the same consumer.
#pragma once
#include <bitset>
#include <cstdint>

namespace rt::gfx::bridge_fast {
inline bool bpRegister(std::uint8_t reg) {
    // RL-NX: TEV order, texture-coordinate scale, TEV combiner and TEV colors.
    // Texture bindings, masks, tokens, copies, markers and overrides stay slow.
    return (reg>=0x28 && reg<=0x3f) || (reg>=0xc0 && reg<=0xe7);
}
inline bool applyBp(const std::uint8_t* p,std::uint32_t length,std::uint32_t (&bp)[256],
                    std::bitset<256>& valid,std::uint32_t& mask) {
    if(length!=5 || p[0]!=0x61 || !bpRegister(p[1]))return false;
    const std::uint32_t raw=(std::uint32_t(p[1])<<24)|(std::uint32_t(p[2])<<16)|
                            (std::uint32_t(p[3])<<8)|p[4];
    const auto reg=p[1];
    bp[reg]=(bp[reg]&~mask)|(raw&mask&0xffffffu);
    mask=0xffffffu;
    valid[reg]=true; // RL-NX: u8 range proves this unchecked bitset subscript valid.
    return true;
}
} // namespace rt::gfx::bridge_fast
