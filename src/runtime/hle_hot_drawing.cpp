// RL-NX: Stage 46. Guarded native entry, translated fallback and diagnostic counters.
#include "funcs.h"
#include "runtime.h"
#include "native_span.h"
#include <array>
#include <atomic>
#include <cmath>
#include <utility>
#include "native_fifo.h"
#include "hw/gx_fifo.h"
namespace rt {
bool hotMasterOn();bool hotFunctionDisabled(u32);bool hotCollisionOn();
namespace {
bool disabled=false;std::atomic<u64> calls{0},fallbacks{0};
std::atomic<bool> groupOn{true};
bool enabled(){return hotMasterOn() && groupOn.load(std::memory_order_relaxed) && !disabled;}
// RL-NX: Stage 46. Patch six BP IDs and emit their ordered 30-byte packet.
// Palette callback textures retain the original call and FIFO semantics.
bool loadTexturePreloaded(Ctx& c) {
    const u32 sp = c.r[1], texAddr = c.r[3], regAddr = c.r[4], unit = c.r[5];
    if (sp < 0x80000028u || sp > 0x8ffffff8u || unit >= 8u) return false;
    if (g_trace || RT_WATCHING() || (g_irqPending && !g_oracleIo) || !gxNativeFifoReady()) return false;
    // RL-NX (Stage123): Fast MEM1 arena path replaces 7 nativeSpan() calls + 15-pair overlap loop.
    if (inArenaN(texAddr, 32u) && inArenaN(regAddr, 8u) && inArenaN(sp - 40u, 48u)) [[likely]] {
        u8* const texture = arenaPtr(texAddr);
        if (!(texture[31] & 2u)) return false;
        const u32 contextAddress = ld32be(arenaPtr(0x80095b60u));
        if (inArenaN(contextAddress, 0x4f4u)) [[likely]] {
            u8* const region = arenaPtr(regAddr);
            u8* const state = arenaPtr(contextAddress);
            const u8* const ids = arenaPtr(0x80095b78u);
            u8* const savedLR = arenaPtr(sp + 4u);
            // Only verify the mutable outputs don't alias each other or the fixed globals.
            if (!nativeOverlap(texture, 32u, region, 8u) &&
                !nativeOverlap(texture, 32u, state, 0x4f4u) &&
                !nativeOverlap(region, 8u, state, 0x4f4u) &&
                !nativeOverlap(savedLR, 4u, texture, 32u) &&
                !nativeOverlap(savedLR, 4u, region, 8u) &&
                !nativeOverlap(savedLR, 4u, state, 0x4f4u)) [[likely]] {
                u32 words[6] = {ld32be(texture), ld32be(texture + 4), ld32be(texture + 8),
                                ld32be(region), ld32be(region + 4), ld32be(texture + 12)};
                u8 pkt[30];
                for (unsigned i = 0; i < 6; ++i) {
                    words[i] = (words[i] & 0xffffffu) | (u32(ids[8 * i + unit]) << 24);
                    pkt[i * 5] = 0x61;
                    st32be(pkt + i * 5 + 1, words[i]);
                }
                st32be(savedLR, c.lr);
                st32be(texture, words[0]);
                st32be(texture + 4, words[1]);
                st32be(texture + 8, words[2]);
                st32be(region, words[3]);
                st32be(region + 4, words[4]);
                st32be(texture + 12, words[5]);
                gxNativeFifoAppend(pkt, 30u);
                st32be(state + 1116 + unit * 4, words[2]);
                st32be(state + 1148 + unit * 4, words[0]);
                st32be(state + 1264, ld32be(state + 1264) | 1u);
                state[2] = 0;
                state[3] = 1;
                c.r[3] = c.r[4] = contextAddress;
                return true;
            }
        }
    }
    const u8* slot=nativeSpan(0x80095b60u,4,false);
    const u8* ids=nativeSpan(0x80095b78u,48,false);
    const u8* input=nativeSpan(texAddr,32,false);
    const u8* regionInput=nativeSpan(regAddr,8,false);
    u8* texture=nativeSpan(texAddr,32,true);
    u8* region=nativeSpan(regAddr,8,true);
    u8* frame=nativeSpan(sp-40,48,true);
    u8* savedLR=frame?frame+44:nullptr;
    if(!slot || !ids || !input || !regionInput || !texture || !region || !savedLR ||
       input!=texture || regionInput!=region || !(input[31]&2u) ||
       sp>0xfffffffbu) return false;
    const u32 contextAddress=ld32be(slot);
    u8* state=nativeSpan(contextAddress,0x4f4,true);
    const u8* stateRead=nativeSpan(contextAddress,0x4f4,false);
    if(!state || stateRead!=state) return false;
    const std::array<std::pair<const u8*,u32>,6> operands={{{texture,32},{region,8},{state,0x4f4},{ids,48},{slot,4},{frame,48}}};
    for(unsigned i=0;i<operands.size();++i)for(unsigned j=0;j<i;++j)
        if(nativeOverlap(operands[i].first,operands[i].second,operands[j].first,operands[j].second)) return false;
    std::array<u32,6> words={ld32be(texture),ld32be(texture+4),ld32be(texture+8),
                             ld32be(region),ld32be(region+4),ld32be(texture+12)};
    native_fifo::Packet<30> packet;
    for(unsigned i=0;i<6;++i) {
        words[i]=(words[i]&0xffffffu)|(u32(ids[8*i+unit])<<24);
        packet.byte(0x61);packet.word(words[i]);
    }
    st32be(savedLR,c.lr);
    for(unsigned i=0;i<3;++i)st32be(texture+4*i,words[i]);
    st32be(region,words[3]);st32be(region+4,words[4]);st32be(texture+12,words[5]);
    gxNativeFifoAppend(packet.bytes.data(),packet.length);
    st32be(state+1116+unit*4,words[2]);st32be(state+1148+unit*4,words[0]);
    st32be(state+1264,ld32be(state+1264)|1u);
    state[2]=0;state[3]=1;
    c.r[3]=c.r[4]=contextAddress;
    return true;
}

} // namespace
void hotDrawingTotals(const char* phase){
    logf("hot-native","%s 800350DC enabled=%d calls=%llu fallback=%llu",phase,enabled(),
         (unsigned long long)calls.load(),(unsigned long long)fallbacks.load());
}
void hotDrawingBoot(bool on){disabled=hotFunctionDisabled(0x800350dc);groupOn.store(on);}
void setHotDrawing(bool on){groupOn.store(on);hotDrawingTotals("drawing");}
bool hotDrawingOn(){return groupOn.load();}
void hle_TexturePreloadedHot(Ctx& c){
#if defined(RL_NX_ORACLE)
    oracleProbe(0x800350dc,c);
#endif
    if(enabled() && loadTexturePreloaded(c)){
        if(g_oracleIo)logf("hot-oracle","800350DC ran native");
        else {
            // RL-NX (Stage123): Avoid per-call atomic RMW on Core 1 hot path.
            const u64 prev = calls.load(std::memory_order_relaxed);
            calls.store(prev + 1, std::memory_order_relaxed);
            if (prev == 0) hotDrawingTotals("first native");
        }
        return;
    }
    if(!g_oracleIo)fallbacks.fetch_add(1,std::memory_order_relaxed);
    f_800350DC_orig(c);
}

#if defined(RL_NX_ORACLE)
bool hotDrawingFixtureActive=false;
void hotDrawingOracleFrame(const Ctx& saved){
    if(!enabled())return;
    constexpr u32 base=0x8f0a0000,root=0x80095b60,ids=0x80095b78;
    static std::array<u8,0x6000> prior;std::array<u8,48> priorIds;
    memcpy(prior.data(),arenaPtr(base),prior.size());memcpy(priorIds.data(),arenaPtr(ids),48);const u32 priorRoot=rd32(root);
    memset(arenaPtr(base),0,prior.size());wr32(root,base+0x3000);
    for(unsigned i=0;i<48;++i)wr8(ids+i,0x80+i);
    Ctx c=saved;c.r[1]=base+0x5000;c.r[3]=base+0x1000;c.r[4]=base+0x2000;c.r[5]=3;c.lr=0x7fc12340;
    wr8(c.r[3]+31,2);for(unsigned i=0;i<4;++i)wr32(c.r[3]+4*i,0x12340+i);
    wr32(c.r[4],0x54321);wr32(c.r[4]+4,0xabcde);
    hotDrawingFixtureActive=true;oracleProbe(0x800350dc,c);hotDrawingFixtureActive=false;
    memcpy(arenaPtr(base),prior.data(),prior.size());memcpy(arenaPtr(ids),priorIds.data(),48);wr32(root,priorRoot);
}
#endif
} // namespace rt
