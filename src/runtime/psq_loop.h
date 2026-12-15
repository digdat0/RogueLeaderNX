// RL-NX: Typed quantization for guarded 7FCC3494, 7FCC37DC and 7FCC33C4; generic accessors remain fallback.
#pragma once
bool psqLoopEnter(const Ctx& c);
bool psqLoop37Enter(const Ctx& c); // RL-NX: Stage 39 independent entry preference and formats.
bool psqLoop33Enter(const Ctx& c); // RL-NX:
// RL-NX: Exact power-of-two scales decoded at compile time from the signed six-bit GQR fields.
template<u32 G,bool Load> constexpr float psqLoopScale() {
    constexpr u32 bits=(G>>(Load?24:8))&63;
    constexpr int exponent=(bits&32)?int(bits)-64:int(bits);
    int n=Load?-exponent:exponent;float value=1.0f;
    while(n>0){value*=2.0f;--n;}while(n<0){value*=0.5f;++n;}return value;
}

// RL-NX: Never page in or change protections on the specialized path; misses use the original accessor.
// RL-NX (Stage108): Keep only inArenaN inline; out-of-line locked-cache/VM lookup shrinks 7FCC3494/37DC/33C4 I-cache footprint.
#if defined(__SWITCH__)
RT_PRESERVE_MOST u8* psqLoopNonArena(u32 a,u32 n,bool write);
__attribute__((always_inline)) inline u8* psqLoopPointer(u8* M,u32 a,u32 n,bool write) {
    if(inArenaN(a,n)) [[likely]] return arenaPtrM(M,a);
    return psqLoopNonArena(a,n,write);
}
#else
__attribute__((always_inline)) inline u8* psqLoopPointer(u8* M,u32 a,u32 n,bool write) {
    if(inArenaN(a,n))return arenaPtrM(M,a);
    if(a-kLockedCacheBase<kLockedCacheLen && (a&(kLockedCacheLen-1))+n<=kLockedCacheLen)
        return lockedCachePtr()+(a&(kLockedCacheLen-1));
    if(isVm(a) && !crossesPage(a,n)) {
        auto* p=(write?g_vmWrite:g_vmRead)[(a-kVmStart)>>12];
        if(p)return p+(a&4095);
    }
    return nullptr;
}
#endif

// RL-NX: Template values are the formats installed by 7FCC02C0; guards also cover changes at safepoints.
template<u32 G> __attribute__((always_inline)) inline PsPairF psqLoopLdF(Ctx& c,u8* M,u32 a,bool w,u32 current,bool enabled) {
    constexpr u32 type=(G>>16)&7,one=(type==5||type==7)?2:1;
    static_assert(type>=4&&type<=7); // RL-NX: only the caller's proven integer formats.
    if(enabled && current==G && !RT_WATCHING()) {
        if(const u8* p=psqLoopPointer(M,a,w?one:2*one,false)) {
            ++rl_pm.psqLdQ;
            // RL-NX: Stage 39 covers GQR1–4 as well as the existing GQR5–7 specialization.
            constexpr float scale=psqLoopScale<G,true>();
            const auto read=[](const u8* q) {
                if constexpr(type==4)return float(q[0]);
                else if constexpr(type==6)return float(s8(q[0]));
                else {
                    u16 raw;
                    memcpy(&raw,q,2);
                    const u16 be=__builtin_bswap16(raw);
                    if constexpr(type==5)return float(be);
                    else return float(s16(be));
                }
            };
            return {read(p)*scale,w?1.0f:read(p+one)*scale};
        }
    }
    return psqLdF(c,M,a,w,current);
}

template<u32 G> __attribute__((always_inline)) inline void psqLoopStF(Ctx& c,u8* M,u32 a,bool w,u32 current,bool enabled,float x,float y) {
    constexpr u32 type=G&7,one=(type==5||type==7)?2:1;
    static_assert(type>=4&&type<=7); // RL-NX: no reinterpretation of float/reserved formats.
    const u32 n=w?one:2*one;
    if(enabled && current==G && !RT_WATCHING()) {
        u8* const gp=g_gpCur;
        const bool pipe=(a&0xfffffff8u)==0xcc008000u && gp<g_gpLimitP;
        u8* p=pipe?gp:psqLoopPointer(M,a,n,true);
        if(p) {
            ++rl_pm.psqStQ;
            // RL-NX: Same float multiplication, NaN-to-min, clamp, then truncation as quantize<T>.
            const auto quant=[](float value){
                constexpr float scale=psqLoopScale<G,false>(); // RL-NX: retain the original float multiply.
                constexpr float lo=type==7?-32768.0f:type==6?-128.0f:0.0f; // RL-NX: signed and unsigned minima unchanged.
                constexpr float hi=type==7?32767.0f:type==6?127.0f:type==5?65535.0f:255.0f; // RL-NX: exact destination range.
                float f=value*scale;if(!(f>=lo))f=lo;if(f>hi)f=hi;return s32(f);
            };
            const auto put=[&](u8* q,float value){const u32 v=u32(quant(value));
                if constexpr(one==2){const u16 be=__builtin_bswap16(u16(v));memcpy(q,&be,2);}else q[0]=u8(v);};
            put(p,x);if(!w)put(p+one,y);
            if(pipe){g_gpCur=gp+n;if(gp+n>=g_gpLimitP)gxGatherBurst();}
            return;
        }
    }
    psqStF(c,M,a,w,current,x,y);
}
