// RL-NX: Stage 22a. Native whole-array replacements for the sampled MusyX HI effect.
#include "funcs.h"
#include "runtime.h"
#include "native_reverb.h"
#include "native_span.h" // RL-NX: resident VM work records, without worker page faults.
#include "hw/musyx_dsp.h" // RL-NX: never overlap the active DSP transaction.
#if defined(__SWITCH__)
#include "../../switch/src/native_jobs.h" // RL-NX: plain native kernels only.
#endif
#include <atomic>
#include <cmath>

namespace rt {
namespace {
std::atomic<bool> s_enabled{false};
namespace nr=native_reverb;
struct Span { uintptr_t begin,end; }; // RL-NX: host intervals catch VM/MEM1 aliases.
struct Batch {
    nr::Channel channels[3]{};
    Span spans[32]{};unsigned used=0; // RL-NX: include three predelay rings.
    u8* state=nullptr;
    bool allMem1=true; // RL-NX (Stage162): async Core 2 reverb requires MEM1-only spans (immune to VM eviction)
    bool add(u32 a,u32 n,u8*& p) {
        // RL-NX: A resident contiguous VM lease is as safe as cached MEM1 while the caller joins.
        if((a&3)||used==32)return false;
        p=nativeSpan(a,n,true);if(!p)return false;
        if(!inArenaN(a,n))allMem1=false;
        const uintptr_t begin=reinterpret_cast<uintptr_t>(p);
        for(unsigned i=0;i<used;++i)if(begin<spans[i].end&&spans[i].begin<begin+n)return false;
        spans[used++]={begin,begin+n};return true;
    }
    bool init(u32 address) {
        if(!add(address,0x1c4,state))return false;
        // RL-NX: The original's +1B8 predelay store must remain within its allocated ring.
        const u32 pre=nr::load(state+0x1a4);
        return pre==0 || (pre>=111 && pre<=3200);
    }
    bool channel(unsigned k,u32 samples,unsigned slot) {
        if(k>=3)return false;
        auto& j=channels[slot];
        if(!add(samples,640,j.samples))return false;
        for(unsigned i=0;i<6;++i) {
            // RL-NX: GSWE64 uses the records at +B4 as its comb bank.
            auto& d=i<3 ? j.comb[i] : j.allpass[i-3];
            d.descriptor=state+(i<3?0xb4:0)+k*60+(i%3)*20;
            d.in=nr::load(d.descriptor);d.out=nr::load(d.descriptor+4);d.length=nr::load(d.descriptor+8);
            if(!d.length || (d.length&3) || d.in>=d.length || d.out>=d.length || ((d.in|d.out)&3))return false;
            d.last=nr::readFloat(d.descriptor+16);
            if(!add(nr::load(d.descriptor+12),d.length,d.ring))return false;
        }
        const u32 pre=nr::load(state+0x1a4);
        if(pre) {
            const u32 base=nr::load(state+0x1ac+4*k),cursor=nr::load(state+0x1b8+4*k);
            u8* ring=nullptr;
            if(cursor<base || cursor-base>pre*4-4 || ((cursor-base)&3) || !add(base,pre*4,ring))return false;
            j.preCursor=ring+(cursor-base);j.preStore=ring+0x1b8;
            j.preNext=cursor+4==base+(pre-1)*4?base:cursor+4;
        }
        j.color=nr::readFloat(state+0x168);j.damping=nr::readFloat(state+0x1a0);
        j.lowpass=state+0x190+4*k;
        for(unsigned i=0;i<3;++i)j.coefficients[i]=nr::readFloat(state+0x16c+12*k+4*i);
        const float volume=bflt(rd32(0x8009bfd0u));
        j.scale=bflt(rd32(0x8009bfd4u));
        j.wet=nr::readFloat(state+0x19c)*volume;j.dry=volume-j.wet;
        return true;
    }
};
// RL-NX: Match observable nonvolatile paired halves, including fmr's unchanged PS1.
void finishContext(Ctx& c,const nr::Channel& j,u32 samples,u32 state) {
    c.r[3]=samples+636;c.r[4]=state;
    c.f[2]=c.ps1[2]=double(j.color);
    c.ps1[14]=double(j.finalMix);c.ps1[15]=double(j.damping);c.ps1[16]=double(j.initialComb);
    for(unsigned i=0;i<2;++i)c.ps1[17+i]=double(j.comb[i+1].last);
    for(unsigned i=0;i<3;++i){c.ps1[19+i]=double(j.allpass[i].last);c.ps1[22+i]=double(j.coefficients[i]);}
    c.ps1[25]=double(j.initialLowpass);
}
void note(bool batch) {
    static u64 calls=0,batches=0;
    if(g_oracleIo)return; // RL-NX: probe passes are not gameplay work.
    ++calls;if(batch)++batches;
    if(calls<=2 || !(calls&(calls-1)))logf("native-reverb","calls=%llu batches=%llu samples=%llu",
        (unsigned long long)calls,(unsigned long long)batches,(unsigned long long)(160*(calls+2*batches)));
}
} // namespace
void setNativeReverb(bool on) {
    s_enabled.store(on,std::memory_order_relaxed);
    logf("native-reverb","NATIVE REVERB %s (R2_NATIVE_REVERB / - menu NATIVE REVERB)",on?"on":"off");
}
bool nativeReverbOn() { return !RT_WATCHING()&&s_enabled.load(std::memory_order_relaxed); } // RL-NX: keep watched guest stores visible.

void hle_ReverbHIChannel(Ctx& c) {
#if defined(RL_NX_ORACLE)
    oracleProbe(0x8002759cu,c); // RL-NX: the HLE wrapper bypasses the generated entry probe.
#endif
#if defined(__SWITCH__) && defined(__aarch64__) && !defined(RL_NX_ORACLE)
    rlnxNativeCore2WaitAsync(); // RL-NX (Stage162): ensure any prior async reverb batch completed
#endif
    if(nativeReverbOn()) {
        Batch b;
        if(b.init(c.r[4]) && b.channel(c.r[5],c.r[3],0)) {
            const u32 samples=c.r[3],state=c.r[4];
            nr::process(b.channels[0]);finishContext(c,b.channels[0],samples,state);note(false);return;
        }
    }
    f_8002759C_orig(c);
}
void hle_ReverbHIBatch(Ctx& c) {
#if defined(RL_NX_ORACLE)
    oracleProbe(0x80027aa8u,c); // RL-NX: validate the entire array replacement.
#endif
#if defined(__SWITCH__) && defined(__aarch64__) && !defined(RL_NX_ORACLE)
    rlnxNativeCore2WaitAsync(); // RL-NX (Stage162): join any prior async reverb batch before reading state
#endif
    if(nativeReverbOn()) {
        Batch b;const u32 state=c.r[6],samples[3]={c.r[3],c.r[4],c.r[5]};
        if(b.init(state) && b.channel(0,samples[0],0) && b.channel(1,samples[1],1) && b.channel(2,samples[2],2)) {
            // RL-NX: Finish validation before the first write. Cross-talk stays ordered on the caller.
            const float zero=bflt(rd32(0x8009bfa0u)),half=bflt(rd32(0x8009bfd8u)),one=bflt(rd32(0x8009bfa4u));
            const float cross=nr::readFloat(b.state+0x1a8);
            if(cross!=zero) {
                // RL-NX: A guest cross-talk call could take a safepoint and evict validated VM spans.
                // The whole-array native step has no guest events before the channel join.
                const float start=float(half*cross),end=float(one-start);
                nr::crossTalk(b.channels[0].samples,b.channels[1].samples,start,end,bflt(rd32(0x8009bfd0u)),c.fpscr);
                c.f[1]=c.ps1[1]=double(start);
            } else {
                c.f[1]=s2d(d2s(c.f[1]));c.ps1[1]=s2d(d2s(c.ps1[1]));
            }
            wr32(c.r[1]+4,c.lr); // RL-NX: Parent saves LR above its entry stack pointer.
            // RL-NX (Stage160): 3-channel 4-lane NEON processTriple on non-oracle console builds (single-pass L/R/S
            // with low-GPR comb/allpass bank sub-passes). Keep bit-exact f64 processPair+process under RL_NX_ORACLE.
#if defined(__SWITCH__) && defined(__aarch64__) && !defined(RL_NX_ORACLE)
            // RL-NX (Stage162): Fire-and-forget async Core 2 reverb when all spans are in MEM1.
            // Sole caller f_80026EA4 returns immediately; DSP reads aux buffers on next 5ms list (joined in musyxDspMail).
            bool asyncLaunched = false;
            if (b.allMem1 && !g_oracleIo && !g_trace && !RT_WATCHING()) {
                static nr::Channel s_asyncCh[3]; // plain static (zero .tbss growth)
                s_asyncCh[0] = b.channels[0];
                s_asyncCh[1] = b.channels[1];
                s_asyncCh[2] = b.channels[2];
                b.channels[2].initialComb = b.channels[2].comb[0].last;
                b.channels[2].initialLowpass = nr::readFloat(b.channels[2].lowpass);
                asyncLaunched = rlnxNativeCore2Async([](void*) {
                    nr::processTriple(s_asyncCh[0], s_asyncCh[1], s_asyncCh[2]);
                }, nullptr);
            }
            if (!asyncLaunched) {
                // RL-NX (Stage166): When VM spans preclude fire-and-forget async, split channels synchronously across
                // Core 2 (L+R pair) and Core 1 (S) while Core 1 joins (resident VM spans are safe through the join).
                struct RevSplit166 { nr::Channel* ch; };
                RevSplit166 sp{b.channels};
                if (!rlnxNativeCore2(
                        [](void* p) { auto* s = static_cast<RevSplit166*>(p); nr::processPair(s->ch[0], s->ch[1]); }, &sp,
                        [](void* p) { auto* s = static_cast<RevSplit166*>(p); nr::process(s->ch[2]); }, &sp)) {
                    nr::processTriple(b.channels[0], b.channels[1], b.channels[2]);
                }
            }
#elif defined(__aarch64__) && !defined(RL_NX_ORACLE)
            nr::processTriple(b.channels[0], b.channels[1], b.channels[2]);
#elif defined(__aarch64__)
            nr::processPair(b.channels[0], b.channels[1]);
            nr::process(b.channels[2]);
#else
            for(auto& j:b.channels)nr::process(j);
#endif
            finishContext(c,b.channels[2],samples[2],state);
            c.ps1[29]=double(zero);c.ps1[30]=double(half);c.ps1[31]=double(one);
            note(true);return;
        }
    }
    // RL-NX: A passing oracle fallback is not evidence that the native kernel ran.
    static unsigned rejected=0;
    if(nativeReverbOn() && !g_oracleIo && rejected++<3)
        logf("native-reverb","batch fallback: buffers=%08X/%08X/%08X state=%08X predelay=%u",
             c.r[3],c.r[4],c.r[5],c.r[6],peekGuest32(c.r[6]+0x1a4));
    f_80027AA8_orig(c);
}
} // namespace rt
