// RL-NX: Stage 22a. Whole-buffer MusyX HI reverb, with explicit guest rounding.
// Algorithm and offsets verified against GSWE64 HandleReverb; AxioDL/musyx is CC0.
#pragma once
#include <cmath>
#include <cstdint>
#include <cstring>
#if defined(__aarch64__)
#include <arm_neon.h>
#endif

namespace rt::native_reverb {
using Word=uint32_t;
inline Word load(const uint8_t* p) { Word v; std::memcpy(&v,p,4); return __builtin_bswap32(v); }
inline void store(uint8_t* p,Word v) { v=__builtin_bswap32(v); std::memcpy(p,&v,4); }
inline float fromBits(Word v) { float f;std::memcpy(&f,&v,4);return f; }
inline Word bits(float f) { Word v;std::memcpy(&v,&f,4);return v; }
inline float readFloat(const uint8_t* p) { return fromBits(load(p)); }
inline void writeFloat(uint8_t* p,float f) { store(p,bits(f)); }
inline float madd(float a,float b,float c) { return float(std::fma(double(a),double(b),double(c))); }
inline Word truncate(float x) {
#if defined(__aarch64__)
    // RL-NX (Stage110): AArch64 fcvtzs saturates <-2^31 to 0x80000000 and >=2^31 to 0x7fffffff in 1 instruction; only NaN needs guard.
    if (x != x) [[unlikely]] return 0x80000000u;
    int32_t r;
    asm("fcvtzs %w0, %s1" : "=r"(r) : "w"(x));
    return Word(r);
#else
    if (std::isnan(x) || double(x)<-2147483648.0) return 0x80000000u;
    if (double(x)>=2147483648.0) return 0x7fffffffu;
    return Word(int32_t(x));
#endif
}
// RL-NX: Cross-talk uses fctiw (the guest rounding mode), not the channel's truncating fctiwz.
inline Word rounded(float value,Word mode) {
    double result;
    switch(mode&3){case 1:result=std::trunc(double(value));break;case 2:result=std::ceil(double(value));break;
    case 3:result=std::floor(double(value));break;default:result=std::nearbyint(double(value));break;}
    if(std::isnan(result)||result<-2147483648.0)return 0x80000000u;
    if(result>=2147483648.0)return 0x7fffffffu;
    return Word(int32_t(result));
}
// RL-NX: Preserve the original asymmetric coefficient scaling and separate product roundings.
inline void crossTalk(uint8_t* left,uint8_t* right,float start,float end,float scale,Word mode) {
    const float scaledStart=float(start*scale),scaledEnd=float(end*scale);
    for(unsigned i=0;i<160;++i) {
        const float a=float(int32_t(load(left+4*i))),b=float(int32_t(load(right+4*i)));
        const float leftMix=float(float(a*end)+float(b*start));
        const float rightMix=float(float(a*scaledStart)+float(b*scaledEnd));
        store(left+4*i,rounded(leftMix,mode));store(right+4*i,rounded(rightMix,mode));
    }
}
struct Delay { uint8_t* descriptor;uint8_t* ring;Word in,out,length;float last; };
struct Channel {
    uint8_t* samples;uint8_t* lowpass;
    // RL-NX: GSWE64 stores its incremented predelay pointer into preLine+1B8, not the work record.
    // Preserve that instruction's byte effect, including overlap with the selected sample cell.
    uint8_t* preCursor=nullptr;uint8_t* preStore=nullptr;Word preNext=0;
    Delay comb[3],allpass[3];
    float coefficients[3],color,damping,wet,dry,scale;
    float initialComb,initialLowpass,finalMix;
};
// RL-NX: A delay's old output feeds the filter before reading and advancing its ring.
inline float exchange(Delay& d,float input) {
    writeFloat(d.ring+d.in,input);
    const float next=readFloat(d.ring+d.out);
    d.in+=4;if(d.in==d.length)d.in=0;
    d.out+=4;if(d.out==d.length)d.out=0;
    d.last=next;return next;
}
inline float allpass(Delay& d,float x,float color) {
    const float old=d.last;
    const float input=madd(color,old,x);
    const float result=float(-std::fma(double(color),double(input),-double(old)));
    exchange(d,input);return result;
}
inline void finish(Delay& d) {
    store(d.descriptor,d.in);store(d.descriptor+4,d.out);writeFloat(d.descriptor+16,d.last);
}
// RL-NX: One independent channel owns 160 samples, six rings, and its state fields.
// No Ctx, guest calls, allocator, event delivery, or mutable global state reaches a worker.
// RL-NX (Stage100): register-resident delay step using non-aliasing uint32_t* rings (disjointness + 4B alignment proven by Batch::add).
inline float loadFloatW(const uint32_t* p, Word byteOff) {
    Word v;
    std::memcpy(&v, reinterpret_cast<const uint8_t*>(p) + byteOff, 4);
    return fromBits(__builtin_bswap32(v));
}
inline void storeFloatW(uint32_t* p, Word byteOff, float f) {
    const Word v = __builtin_bswap32(bits(f));
    std::memcpy(reinterpret_cast<uint8_t*>(p) + byteOff, &v, 4);
}
inline void process(Channel& j) {
    float low=readFloat(j.lowpass);
    j.initialLowpass=low;j.initialComb=j.comb[0].last;
    uint32_t* __restrict samples = reinterpret_cast<uint32_t*>(j.samples);
    uint32_t* __restrict cRing0 = reinterpret_cast<uint32_t*>(j.comb[0].ring);
    uint32_t* __restrict cRing1 = reinterpret_cast<uint32_t*>(j.comb[1].ring);
    uint32_t* __restrict cRing2 = reinterpret_cast<uint32_t*>(j.comb[2].ring);
    uint32_t* __restrict aRing0 = reinterpret_cast<uint32_t*>(j.allpass[0].ring);
    uint32_t* __restrict aRing1 = reinterpret_cast<uint32_t*>(j.allpass[1].ring);
    uint32_t* __restrict aRing2 = reinterpret_cast<uint32_t*>(j.allpass[2].ring);
    Word cIn0=j.comb[0].in>>2, cOut0=j.comb[0].out>>2; const Word cLen0=j.comb[0].length>>2; float cLast0=j.comb[0].last;
    Word cIn1=j.comb[1].in>>2, cOut1=j.comb[1].out>>2; const Word cLen1=j.comb[1].length>>2; float cLast1=j.comb[1].last;
    Word cIn2=j.comb[2].in>>2, cOut2=j.comb[2].out>>2; const Word cLen2=j.comb[2].length>>2; float cLast2=j.comb[2].last;
    Word aIn0=j.allpass[0].in>>2, aOut0=j.allpass[0].out>>2; const Word aLen0=j.allpass[0].length>>2; float aLast0=j.allpass[0].last;
    Word aIn1=j.allpass[1].in>>2, aOut1=j.allpass[1].out>>2; const Word aLen1=j.allpass[1].length>>2; float aLast1=j.allpass[1].last;
    Word aIn2=j.allpass[2].in>>2, aOut2=j.allpass[2].out>>2; const Word aLen2=j.allpass[2].length>>2; float aLast2=j.allpass[2].last;
    const float coeff0=j.coefficients[0], coeff1=j.coefficients[1], coeff2=j.coefficients[2];
    const float color=j.color, damping=j.damping, wet=j.wet, dry=j.dry, scale=j.scale;
    // RL-NX (Stage110/116): Hoist double conversions, word-indexed branchless ring wrap, & NEON 2-lane comb pair.
    const double dColor=double(color), dDamp=double(damping), dWet=double(wet), dCoeff2=double(coeff2);
#if defined(__aarch64__)
    const float64x2_t vCoeff01 = {double(coeff0), double(coeff1)};
#else
    const double dCoeff0=double(coeff0), dCoeff1=double(coeff1);
#endif
    float finalMix = j.finalMix;
    auto stepDelay = [](uint32_t* __restrict ring, Word& in, Word& out, Word len, float& last, float input) __attribute__((always_inline)) -> float {
        ring[in] = __builtin_bswap32(bits(input));
        const float next = fromBits(__builtin_bswap32(ring[out]));
        const Word nin = in + 1u;
        const Word nout = out + 1u;
        in = (nin == len) ? 0u : nin;
        out = (nout == len) ? 0u : nout;
        last = next;
        return next;
    };
    auto stepAllpass = [&](uint32_t* __restrict ring, Word& in, Word& out, Word len, float& last, float x) __attribute__((always_inline)) -> float {
        const double dOld = double(last);
        const float input = float(std::fma(dColor, dOld, double(x)));
        const float result = float(-std::fma(dColor, double(input), -dOld));
        stepDelay(ring, in, out, len, last, input);
        return result;
    };
    if (!j.preCursor) {
#if defined(__aarch64__)
        // RL-NX (Stage117): Batch 4-sample NEON big-endian load/int->float & float->int/NaN-guard/store.
        const uint32x4_t vNanVal = vdupq_n_u32(0x80000000u);
        for (unsigned i = 0; i < 160; i += 4) {
            const uint8x16_t rawB = vld1q_u8(reinterpret_cast<const uint8_t*>(samples + i));
            const int32x4_t s32v = vreinterpretq_s32_u8(vrev32q_u8(rawB));
            const float32x4_t fIn = vcvtq_f32_s32(s32v);
            float outF[4];
            const float inArr[4] = {vgetq_lane_f32(fIn, 0), vgetq_lane_f32(fIn, 1), vgetq_lane_f32(fIn, 2), vgetq_lane_f32(fIn, 3)};
            for (unsigned k = 0; k < 4; ++k) {
                const float sample = inArr[k];
                const double dSample = double(sample);
                const float64x2_t vIn01 = vfmaq_f64(vdupq_n_f64(dSample), vCoeff01, float64x2_t{double(cLast0), double(cLast1)});
                const float comb0 = stepDelay(cRing0, cIn0, cOut0, cLen0, cLast0, float(vgetq_lane_f64(vIn01, 0)));
                const float comb1 = stepDelay(cRing1, cIn1, cOut1, cLen1, cLast1, float(vgetq_lane_f64(vIn01, 1)));
                const float comb2 = stepDelay(cRing2, cIn2, cOut2, cLen2, cLast2, float(std::fma(dCoeff2, double(cLast2), dSample)));
                float filtered = float(float(comb0 + comb1) + comb2);
                filtered = stepAllpass(aRing0, aIn0, aOut0, aLen0, aLast0, filtered);
                filtered = stepAllpass(aRing1, aIn1, aOut1, aLen1, aLast1, filtered);
                low = float(std::fma(dDamp, double(low), double(float(filtered * scale))));
                filtered = stepAllpass(aRing2, aIn2, aOut2, aLen2, aLast2, low);
                finalMix = float(std::fma(dWet, double(filtered), double(float(dry * sample))));
                outF[k] = finalMix;
            }
            const float32x4_t vOutF = vld1q_f32(outF);
            const uint32x4_t vNotNan = vceqq_f32(vOutF, vOutF);
            const uint32x4_t vOutU = vbslq_u32(vNotNan, vreinterpretq_u32_s32(vcvtq_s32_f32(vOutF)), vNanVal);
            vst1q_u8(reinterpret_cast<uint8_t*>(samples + i), vrev32q_u8(vreinterpretq_u8_u32(vOutU)));
        }
#else
        for(unsigned i=0;i<160;++i) {
            Word raw; std::memcpy(&raw, samples + i, 4);
            const float sample=float(int32_t(__builtin_bswap32(raw)));
            const double dSample=double(sample);
            const float comb0=stepDelay(cRing0,cIn0,cOut0,cLen0,cLast0,float(std::fma(dCoeff0,double(cLast0),dSample)));
            const float comb1=stepDelay(cRing1,cIn1,cOut1,cLen1,cLast1,float(std::fma(dCoeff1,double(cLast1),dSample)));
            const float comb2=stepDelay(cRing2,cIn2,cOut2,cLen2,cLast2,float(std::fma(dCoeff2,double(cLast2),dSample)));
            float filtered=float(float(comb0+comb1)+comb2);
            filtered=stepAllpass(aRing0,aIn0,aOut0,aLen0,aLast0,filtered);
            filtered=stepAllpass(aRing1,aIn1,aOut1,aLen1,aLast1,filtered);
            low=float(std::fma(dDamp,double(low),double(float(filtered*scale))));
            filtered=stepAllpass(aRing2,aIn2,aOut2,aLen2,aLast2,low);
            finalMix=float(std::fma(dWet,double(filtered),double(float(dry*sample))));
            const Word outW=__builtin_bswap32(truncate(finalMix));
            std::memcpy(samples + i, &outW, 4);
        }
#endif
    } else {
        uint8_t* preCursor = j.preCursor;
        uint8_t* preStore = j.preStore;
        const Word preNext = j.preNext;
        for(unsigned i=0;i<160;++i) {
            Word raw; std::memcpy(&raw, samples + i, 4);
            const float sample=float(int32_t(__builtin_bswap32(raw)));
            const float source=readFloat(preCursor);writeFloat(preCursor,sample);store(preStore,preNext);
            const double dSource=double(source);
#if defined(__aarch64__)
            const float64x2_t vIn01 = vfmaq_f64(vdupq_n_f64(dSource), vCoeff01, float64x2_t{double(cLast0), double(cLast1)});
            const float comb0=stepDelay(cRing0,cIn0,cOut0,cLen0,cLast0,float(vgetq_lane_f64(vIn01,0)));
            const float comb1=stepDelay(cRing1,cIn1,cOut1,cLen1,cLast1,float(vgetq_lane_f64(vIn01,1)));
#else
            const float comb0=stepDelay(cRing0,cIn0,cOut0,cLen0,cLast0,float(std::fma(dCoeff0,double(cLast0),dSource)));
            const float comb1=stepDelay(cRing1,cIn1,cOut1,cLen1,cLast1,float(std::fma(dCoeff1,double(cLast1),dSource)));
#endif
            const float comb2=stepDelay(cRing2,cIn2,cOut2,cLen2,cLast2,float(std::fma(dCoeff2,double(cLast2),dSource)));
            float filtered=float(float(comb0+comb1)+comb2);
            filtered=stepAllpass(aRing0,aIn0,aOut0,aLen0,aLast0,filtered);
            filtered=stepAllpass(aRing1,aIn1,aOut1,aLen1,aLast1,filtered);
            low=float(std::fma(dDamp,double(low),double(float(filtered*scale))));
            filtered=stepAllpass(aRing2,aIn2,aOut2,aLen2,aLast2,low);
            finalMix=float(std::fma(dWet,double(filtered),double(float(dry*sample))));
            const Word outW=__builtin_bswap32(truncate(finalMix));
            std::memcpy(samples + i, &outW, 4);
        }
    }
    j.finalMix = finalMix;
    j.comb[0].in=cIn0<<2; j.comb[0].out=cOut0<<2; j.comb[0].last=cLast0;
    j.comb[1].in=cIn1<<2; j.comb[1].out=cOut1<<2; j.comb[1].last=cLast1;
    j.comb[2].in=cIn2<<2; j.comb[2].out=cOut2<<2; j.comb[2].last=cLast2;
    j.allpass[0].in=aIn0<<2; j.allpass[0].out=aOut0<<2; j.allpass[0].last=aLast0;
    j.allpass[1].in=aIn1<<2; j.allpass[1].out=aOut1<<2; j.allpass[1].last=aLast1;
    j.allpass[2].in=aIn2<<2; j.allpass[2].out=aOut2<<2; j.allpass[2].last=aLast2;
    for(auto& d:j.comb)finish(d);
    for(auto& d:j.allpass)finish(d);
    writeFloat(j.lowpass,low);
}

#if defined(__aarch64__)
// RL-NX (Stage124): 2-channel simultaneous NEON float64x2_t reverb for hle_ReverbHIBatch channels 0+1.
// Bit-exact with process() (identical double FMA rounding) while cutting FMA latency and loop overhead in half.
inline void processPair(Channel& a, Channel& b) {
    if ((a.preCursor != nullptr) != (b.preCursor != nullptr) ||
        a.coefficients[0] != b.coefficients[0] || a.coefficients[1] != b.coefficients[1] || a.coefficients[2] != b.coefficients[2] ||
        a.color != b.color || a.damping != b.damping || a.wet != b.wet || a.dry != b.dry || a.scale != b.scale) {
        process(a);
        process(b);
        return;
    }
    // RL-NX (Stage131): Split processPair into 2 sequential passes over L1-resident combSum[160] (1280B).
    // Cuts live GPRs from ~52 to ~24 per pass on AArch64 (29 GPRs), eliminating ~25 stack spills/sample
    // while keeping 100% bit-exact 2-channel NEON float64x2_t FMA math and hoisting hasPre out of the loop.
    const bool hasPre = a.preCursor != nullptr;
    uint32_t* __restrict sA = reinterpret_cast<uint32_t*>(a.samples);
    uint32_t* __restrict sB = reinterpret_cast<uint32_t*>(b.samples);

    auto stepD2 = [](uint32_t* __restrict rA, Word& iA, Word& oA, Word lA,
                     uint32_t* __restrict rB, Word& iB, Word& oB, Word lB,
                     float32x2_t& last, float32x2_t inp) __attribute__((always_inline)) -> float32x2_t {
        rA[iA] = __builtin_bswap32(bits(vget_lane_f32(inp, 0)));
        rB[iB] = __builtin_bswap32(bits(vget_lane_f32(inp, 1)));
        const float nA = fromBits(__builtin_bswap32(rA[oA]));
        const float nB = fromBits(__builtin_bswap32(rB[oB]));
        Word niA = iA + 1u, noA = oA + 1u; iA = (niA == lA) ? 0u : niA; oA = (noA == lA) ? 0u : noA;
        Word niB = iB + 1u, noB = oB + 1u; iB = (niB == lB) ? 0u : niB; oB = (noB == lB) ? 0u : noB;
        last = float32x2_t{nA, nB};
        return last;
    };

    float32x2_t combSum[160];
    float32x2_t drySamp[160];
    {
        uint8_t* const preCurA = a.preCursor;
        uint8_t* const preCurB = b.preCursor;
        uint32_t* __restrict cR0A = reinterpret_cast<uint32_t*>(a.comb[0].ring);
        uint32_t* __restrict cR1A = reinterpret_cast<uint32_t*>(a.comb[1].ring);
        uint32_t* __restrict cR2A = reinterpret_cast<uint32_t*>(a.comb[2].ring);
        uint32_t* __restrict cR0B = reinterpret_cast<uint32_t*>(b.comb[0].ring);
        uint32_t* __restrict cR1B = reinterpret_cast<uint32_t*>(b.comb[1].ring);
        uint32_t* __restrict cR2B = reinterpret_cast<uint32_t*>(b.comb[2].ring);
        Word cIn0A=a.comb[0].in>>2, cOut0A=a.comb[0].out>>2; const Word cLen0A=a.comb[0].length>>2;
        Word cIn1A=a.comb[1].in>>2, cOut1A=a.comb[1].out>>2; const Word cLen1A=a.comb[1].length>>2;
        Word cIn2A=a.comb[2].in>>2, cOut2A=a.comb[2].out>>2; const Word cLen2A=a.comb[2].length>>2;
        Word cIn0B=b.comb[0].in>>2, cOut0B=b.comb[0].out>>2; const Word cLen0B=b.comb[0].length>>2;
        Word cIn1B=b.comb[1].in>>2, cOut1B=b.comb[1].out>>2; const Word cLen1B=b.comb[1].length>>2;
        Word cIn2B=b.comb[2].in>>2, cOut2B=b.comb[2].out>>2; const Word cLen2B=b.comb[2].length>>2;
        float32x2_t cLast0 = {a.comb[0].last, b.comb[0].last};
        float32x2_t cLast1 = {a.comb[1].last, b.comb[1].last};
        float32x2_t cLast2 = {a.comb[2].last, b.comb[2].last};
        const float64x2_t vC0 = vdupq_n_f64(double(a.coefficients[0]));
        const float64x2_t vC1 = vdupq_n_f64(double(a.coefficients[1]));
        const float64x2_t vC2 = vdupq_n_f64(double(a.coefficients[2]));

        auto runCombSample = [&](unsigned idx, float32x2_t samp, float32x2_t src) __attribute__((always_inline)) {
            drySamp[idx] = samp;
            const float64x2_t dSamp = vcvt_f64_f32(src);
            const float32x2_t cb0 = stepD2(cR0A, cIn0A, cOut0A, cLen0A, cR0B, cIn0B, cOut0B, cLen0B, cLast0,
                                           vcvt_f32_f64(vfmaq_f64(dSamp, vC0, vcvt_f64_f32(cLast0))));
            const float32x2_t cb1 = stepD2(cR1A, cIn1A, cOut1A, cLen1A, cR1B, cIn1B, cOut1B, cLen1B, cLast1,
                                           vcvt_f32_f64(vfmaq_f64(dSamp, vC1, vcvt_f64_f32(cLast1))));
            const float32x2_t cb2 = stepD2(cR2A, cIn2A, cOut2A, cLen2A, cR2B, cIn2B, cOut2B, cLen2B, cLast2,
                                           vcvt_f32_f64(vfmaq_f64(dSamp, vC2, vcvt_f64_f32(cLast2))));
            combSum[idx] = vadd_f32(vadd_f32(cb0, cb1), cb2);
        };
        if (hasPre) {
            for (unsigned i = 0; i < 160; i += 4) {
                const float32x4_t fInA = vcvtq_f32_s32(vreinterpretq_s32_u8(vrev32q_u8(vld1q_u8(reinterpret_cast<const uint8_t*>(sA + i)))));
                const float32x4_t fInB = vcvtq_f32_s32(vreinterpretq_s32_u8(vrev32q_u8(vld1q_u8(reinterpret_cast<const uint8_t*>(sB + i)))));
                float inA[4], inB[4];
                vst1q_f32(inA, fInA); vst1q_f32(inB, fInB);
                for (unsigned k = 0; k < 4; ++k) {
                    const float32x2_t samp = {inA[k], inB[k]};
                    const float32x2_t src = {readFloat(preCurA), readFloat(preCurB)};
                    writeFloat(preCurA, inA[k]);
                    writeFloat(preCurB, inB[k]);
                    runCombSample(i + k, samp, src);
                }
            }
            store(a.preStore, a.preNext);
            store(b.preStore, b.preNext);
        } else {
            for (unsigned i = 0; i < 160; i += 4) {
                const float32x4_t fInA = vcvtq_f32_s32(vreinterpretq_s32_u8(vrev32q_u8(vld1q_u8(reinterpret_cast<const uint8_t*>(sA + i)))));
                const float32x4_t fInB = vcvtq_f32_s32(vreinterpretq_s32_u8(vrev32q_u8(vld1q_u8(reinterpret_cast<const uint8_t*>(sB + i)))));
                const float32x4x2_t zip = vzipq_f32(fInA, fInB);
                runCombSample(i + 0, vget_low_f32(zip.val[0]), vget_low_f32(zip.val[0]));
                runCombSample(i + 1, vget_high_f32(zip.val[0]), vget_high_f32(zip.val[0]));
                runCombSample(i + 2, vget_low_f32(zip.val[1]), vget_low_f32(zip.val[1]));
                runCombSample(i + 3, vget_high_f32(zip.val[1]), vget_high_f32(zip.val[1]));
            }
        }
        a.comb[0].in=cIn0A<<2; a.comb[0].out=cOut0A<<2; a.comb[0].last=vget_lane_f32(cLast0,0);
        a.comb[1].in=cIn1A<<2; a.comb[1].out=cOut1A<<2; a.comb[1].last=vget_lane_f32(cLast1,0);
        a.comb[2].in=cIn2A<<2; a.comb[2].out=cOut2A<<2; a.comb[2].last=vget_lane_f32(cLast2,0);
        b.comb[0].in=cIn0B<<2; b.comb[0].out=cOut0B<<2; b.comb[0].last=vget_lane_f32(cLast0,1);
        b.comb[1].in=cIn1B<<2; b.comb[1].out=cOut1B<<2; b.comb[1].last=vget_lane_f32(cLast1,1);
        b.comb[2].in=cIn2B<<2; b.comb[2].out=cOut2B<<2; b.comb[2].last=vget_lane_f32(cLast2,1);
    }

    {
        uint32_t* __restrict aR0A = reinterpret_cast<uint32_t*>(a.allpass[0].ring);
        uint32_t* __restrict aR1A = reinterpret_cast<uint32_t*>(a.allpass[1].ring);
        uint32_t* __restrict aR2A = reinterpret_cast<uint32_t*>(a.allpass[2].ring);
        uint32_t* __restrict aR0B = reinterpret_cast<uint32_t*>(b.allpass[0].ring);
        uint32_t* __restrict aR1B = reinterpret_cast<uint32_t*>(b.allpass[1].ring);
        uint32_t* __restrict aR2B = reinterpret_cast<uint32_t*>(b.allpass[2].ring);
        Word aIn0A=a.allpass[0].in>>2, aOut0A=a.allpass[0].out>>2; const Word aLen0A=a.allpass[0].length>>2;
        Word aIn1A=a.allpass[1].in>>2, aOut1A=a.allpass[1].out>>2; const Word aLen1A=a.allpass[1].length>>2;
        Word aIn2A=a.allpass[2].in>>2, aOut2A=a.allpass[2].out>>2; const Word aLen2A=a.allpass[2].length>>2;
        Word aIn0B=b.allpass[0].in>>2, aOut0B=b.allpass[0].out>>2; const Word aLen0B=b.allpass[0].length>>2;
        Word aIn1B=b.allpass[1].in>>2, aOut1B=b.allpass[1].out>>2; const Word aLen1B=b.allpass[1].length>>2;
        Word aIn2B=b.allpass[2].in>>2, aOut2B=b.allpass[2].out>>2; const Word aLen2B=b.allpass[2].length>>2;
        float32x2_t aLast0 = {a.allpass[0].last, b.allpass[0].last};
        float32x2_t aLast1 = {a.allpass[1].last, b.allpass[1].last};
        float32x2_t aLast2 = {a.allpass[2].last, b.allpass[2].last};
        float32x2_t low    = {readFloat(a.lowpass), readFloat(b.lowpass)};
        float32x2_t fin    = {a.finalMix, b.finalMix};
        const float64x2_t vColor = vdupq_n_f64(double(a.color));
        const float64x2_t vDamp  = vdupq_n_f64(double(a.damping));
        const float64x2_t vWet   = vdupq_n_f64(double(a.wet));
        const float32x2_t vDry   = vdup_n_f32(a.dry);
        const float32x2_t vScale = vdup_n_f32(a.scale);
        const uint32x4_t vNanVal = vdupq_n_u32(0x80000000u);

        auto stepAP2 = [&](uint32_t* __restrict rA, Word& iA, Word& oA, Word lA,
                           uint32_t* __restrict rB, Word& iB, Word& oB, Word lB,
                           float32x2_t& last, float32x2_t x) __attribute__((always_inline)) -> float32x2_t {
            const float64x2_t dOld = vcvt_f64_f32(last);
            const float32x2_t inp = vcvt_f32_f64(vfmaq_f64(vcvt_f64_f32(x), vColor, dOld));
            const float32x2_t res = vcvt_f32_f64(vnegq_f64(vfmaq_f64(vnegq_f64(dOld), vColor, vcvt_f64_f32(inp))));
            stepD2(rA, iA, oA, lA, rB, iB, oB, lB, last, inp);
            return res;
        };
        auto runApSample = [&](unsigned idx) __attribute__((always_inline)) -> float32x2_t {
            float32x2_t flt = combSum[idx];
            flt = stepAP2(aR0A, aIn0A, aOut0A, aLen0A, aR0B, aIn0B, aOut0B, aLen0B, aLast0, flt);
            flt = stepAP2(aR1A, aIn1A, aOut1A, aLen1A, aR1B, aIn1B, aOut1B, aLen1B, aLast1, flt);
            low = vcvt_f32_f64(vfmaq_f64(vcvt_f64_f32(vmul_f32(flt, vScale)), vDamp, vcvt_f64_f32(low)));
            flt = stepAP2(aR2A, aIn2A, aOut2A, aLen2A, aR2B, aIn2B, aOut2B, aLen2B, aLast2, low);
            fin = vcvt_f32_f64(vfmaq_f64(vcvt_f64_f32(vmul_f32(vDry, drySamp[idx])), vWet, vcvt_f64_f32(flt)));
            return fin;
        };

        for (unsigned i = 0; i < 160; i += 4) {
            const float32x2_t o0 = runApSample(i + 0);
            const float32x2_t o1 = runApSample(i + 1);
            const float32x2_t o2 = runApSample(i + 2);
            const float32x2_t o3 = runApSample(i + 3);
            const float32x4x2_t uz = vuzpq_f32(vcombine_f32(o0, o1), vcombine_f32(o2, o3));
            const float32x4_t vOA = uz.val[0], vOB = uz.val[1];
            const uint32x4_t uOA = vbslq_u32(vceqq_f32(vOA, vOA), vreinterpretq_u32_s32(vcvtq_s32_f32(vOA)), vNanVal);
            const uint32x4_t uOB = vbslq_u32(vceqq_f32(vOB, vOB), vreinterpretq_u32_s32(vcvtq_s32_f32(vOB)), vNanVal);
            vst1q_u8(reinterpret_cast<uint8_t*>(sA + i), vrev32q_u8(vreinterpretq_u8_u32(uOA)));
            vst1q_u8(reinterpret_cast<uint8_t*>(sB + i), vrev32q_u8(vreinterpretq_u8_u32(uOB)));
        }
        a.finalMix = vget_lane_f32(fin, 0); b.finalMix = vget_lane_f32(fin, 1);
        a.allpass[0].in=aIn0A<<2; a.allpass[0].out=aOut0A<<2; a.allpass[0].last=vget_lane_f32(aLast0,0);
        a.allpass[1].in=aIn1A<<2; a.allpass[1].out=aOut1A<<2; a.allpass[1].last=vget_lane_f32(aLast1,0);
        a.allpass[2].in=aIn2A<<2; a.allpass[2].out=aOut2A<<2; a.allpass[2].last=vget_lane_f32(aLast2,0);
        b.allpass[0].in=aIn0B<<2; b.allpass[0].out=aOut0B<<2; b.allpass[0].last=vget_lane_f32(aLast0,1);
        b.allpass[1].in=aIn1B<<2; b.allpass[1].out=aOut1B<<2; b.allpass[1].last=vget_lane_f32(aLast1,1);
        b.allpass[2].in=aIn2B<<2; b.allpass[2].out=aOut2B<<2; b.allpass[2].last=vget_lane_f32(aLast2,1);
        writeFloat(a.lowpass, vget_lane_f32(low, 0));
        writeFloat(b.lowpass, vget_lane_f32(low, 1));
    }
    for(auto& d:a.comb)finish(d); for(auto& d:a.allpass)finish(d);
    for(auto& d:b.comb)finish(d); for(auto& d:b.allpass)finish(d);
}

// RL-NX (Stage160): 3-channel 4-lane NEON float32x4_t reverb (lanes {L, R, S, 0}).
// Processes each comb/allpass bank in its own 160-sample sub-pass over L1-resident arrays (only 3 delay
// rings = 12 GPRs live per sub-pass, zero stack spills) and naturally supports per-channel coefficients.
inline void processTriple(Channel& a, Channel& b, Channel& c) {
    if ((a.preCursor != nullptr) != (b.preCursor != nullptr) ||
        (a.preCursor != nullptr) != (c.preCursor != nullptr)) {
        processPair(a, b);
        process(c);
        return;
    }
    // RL-NX (Stage161c): Populate initialComb/initialLowpass to match process() for finishContext().
    a.initialComb = a.comb[0].last;
    a.initialLowpass = readFloat(a.lowpass);
    b.initialComb = b.comb[0].last;
    b.initialLowpass = readFloat(b.lowpass);
    c.initialComb = c.comb[0].last;
    c.initialLowpass = readFloat(c.lowpass);
    const bool hasPre = a.preCursor != nullptr;
    uint32_t* __restrict sA = reinterpret_cast<uint32_t*>(a.samples);
    uint32_t* __restrict sB = reinterpret_cast<uint32_t*>(b.samples);
    uint32_t* __restrict sC = reinterpret_cast<uint32_t*>(c.samples);

    float32x4_t drySamp[160];
    float32x4_t srcSamp[160];
    float32x4_t combSum[160];

    // Step 1: Load + byte-swap + int32->float all 3 channels (4 samples/iter), apply optional predelay.
    if (hasPre) {
        uint8_t* const preA = a.preCursor;
        uint8_t* const preB = b.preCursor;
        uint8_t* const preC = c.preCursor;
        for (unsigned i = 0; i < 160; i += 4) {
            const float32x4_t fA = vcvtq_f32_s32(vreinterpretq_s32_u8(vrev32q_u8(vld1q_u8(reinterpret_cast<const uint8_t*>(sA + i)))));
            const float32x4_t fB = vcvtq_f32_s32(vreinterpretq_s32_u8(vrev32q_u8(vld1q_u8(reinterpret_cast<const uint8_t*>(sB + i)))));
            const float32x4_t fC = vcvtq_f32_s32(vreinterpretq_s32_u8(vrev32q_u8(vld1q_u8(reinterpret_cast<const uint8_t*>(sC + i)))));
            float inA[4], inB[4], inC[4];
            vst1q_f32(inA, fA); vst1q_f32(inB, fB); vst1q_f32(inC, fC);
            for (unsigned k = 0; k < 4; ++k) {
                drySamp[i + k] = float32x4_t{inA[k], inB[k], inC[k], 0.0f};
                srcSamp[i + k] = float32x4_t{readFloat(preA), readFloat(preB), readFloat(preC), 0.0f};
                writeFloat(preA, inA[k]);
                writeFloat(preB, inB[k]);
                writeFloat(preC, inC[k]);
            }
        }
        store(a.preStore, a.preNext);
        store(b.preStore, b.preNext);
        store(c.preStore, c.preNext);
    } else {
        for (unsigned i = 0; i < 160; i += 4) {
            const float32x4_t fA = vcvtq_f32_s32(vreinterpretq_s32_u8(vrev32q_u8(vld1q_u8(reinterpret_cast<const uint8_t*>(sA + i)))));
            const float32x4_t fB = vcvtq_f32_s32(vreinterpretq_s32_u8(vrev32q_u8(vld1q_u8(reinterpret_cast<const uint8_t*>(sB + i)))));
            const float32x4_t fC = vcvtq_f32_s32(vreinterpretq_s32_u8(vrev32q_u8(vld1q_u8(reinterpret_cast<const uint8_t*>(sC + i)))));
            const float32x4_t fZ = vdupq_n_f32(0.0f);
            // 4x4 transpose: {fA[k], fB[k], fC[k], 0} for k=0..3
            const float32x4_t t0 = vtrn1q_f32(fA, fB);
            const float32x4_t t1 = vtrn2q_f32(fA, fB);
            const float32x4_t t2 = vtrn1q_f32(fC, fZ);
            const float32x4_t t3 = vtrn2q_f32(fC, fZ);
            const float32x4_t s0 = vcombine_f32(vget_low_f32(t0), vget_low_f32(t2));
            const float32x4_t s1 = vcombine_f32(vget_low_f32(t1), vget_low_f32(t3));
            const float32x4_t s2 = vcombine_f32(vget_high_f32(t0), vget_high_f32(t2));
            const float32x4_t s3 = vcombine_f32(vget_high_f32(t1), vget_high_f32(t3));
            drySamp[i + 0] = srcSamp[i + 0] = s0;
            drySamp[i + 1] = srcSamp[i + 1] = s1;
            drySamp[i + 2] = srcSamp[i + 2] = s2;
            drySamp[i + 3] = srcSamp[i + 3] = s3;
        }
    }

    auto stepD3 = [](uint32_t* __restrict rA, Word& iA, Word& oA, Word lA,
                     uint32_t* __restrict rB, Word& iB, Word& oB, Word lB,
                     uint32_t* __restrict rC, Word& iC, Word& oC, Word lC,
                     float32x4_t& last, float32x4_t inp) __attribute__((always_inline)) -> float32x4_t {
        rA[iA] = __builtin_bswap32(bits(vgetq_lane_f32(inp, 0)));
        rB[iB] = __builtin_bswap32(bits(vgetq_lane_f32(inp, 1)));
        rC[iC] = __builtin_bswap32(bits(vgetq_lane_f32(inp, 2)));
        const float nA = fromBits(__builtin_bswap32(rA[oA]));
        const float nB = fromBits(__builtin_bswap32(rB[oB]));
        const float nC = fromBits(__builtin_bswap32(rC[oC]));
        Word niA = iA + 1u, noA = oA + 1u; iA = (niA == lA) ? 0u : niA; oA = (noA == lA) ? 0u : noA;
        Word niB = iB + 1u, noB = oB + 1u; iB = (niB == lB) ? 0u : niB; oB = (noB == lB) ? 0u : noB;
        Word niC = iC + 1u, noC = oC + 1u; iC = (niC == lC) ? 0u : niC; oC = (noC == lC) ? 0u : noC;
        last = float32x4_t{nA, nB, nC, 0.0f};
        return last;
    };

    // Step 2: 3 comb banks, each in its own low-GPR-pressure sub-pass over L1 combSum[160].
    for (unsigned bank = 0; bank < 3; ++bank) {
        uint32_t* __restrict rA = reinterpret_cast<uint32_t*>(a.comb[bank].ring);
        uint32_t* __restrict rB = reinterpret_cast<uint32_t*>(b.comb[bank].ring);
        uint32_t* __restrict rC = reinterpret_cast<uint32_t*>(c.comb[bank].ring);
        Word iA = a.comb[bank].in >> 2, oA = a.comb[bank].out >> 2; const Word lA = a.comb[bank].length >> 2;
        Word iB = b.comb[bank].in >> 2, oB = b.comb[bank].out >> 2; const Word lB = b.comb[bank].length >> 2;
        Word iC = c.comb[bank].in >> 2, oC = c.comb[bank].out >> 2; const Word lC = c.comb[bank].length >> 2;
        float32x4_t last = {a.comb[bank].last, b.comb[bank].last, c.comb[bank].last, 0.0f};
        const float32x4_t coeff = {a.coefficients[bank], b.coefficients[bank], c.coefficients[bank], 0.0f};
        if (bank == 0) {
            for (unsigned i = 0; i < 160; ++i) {
                const float32x4_t inp = vfmaq_f32(srcSamp[i], coeff, last);
                combSum[i] = stepD3(rA, iA, oA, lA, rB, iB, oB, lB, rC, iC, oC, lC, last, inp);
            }
        } else {
            for (unsigned i = 0; i < 160; ++i) {
                const float32x4_t inp = vfmaq_f32(srcSamp[i], coeff, last);
                combSum[i] = vaddq_f32(combSum[i], stepD3(rA, iA, oA, lA, rB, iB, oB, lB, rC, iC, oC, lC, last, inp));
            }
        }
        a.comb[bank].in = iA << 2; a.comb[bank].out = oA << 2; a.comb[bank].last = vgetq_lane_f32(last, 0);
        b.comb[bank].in = iB << 2; b.comb[bank].out = oB << 2; b.comb[bank].last = vgetq_lane_f32(last, 1);
        c.comb[bank].in = iC << 2; c.comb[bank].out = oC << 2; c.comb[bank].last = vgetq_lane_f32(last, 2);
    }

    // Step 3: Allpass banks 0 & 1 in-place on combSum[160], then lowpass, then allpass bank 2 + wet/dry mix + store.
    const float32x4_t vColor = {a.color, b.color, c.color, 0.0f};
    for (unsigned bank = 0; bank < 2; ++bank) {
        uint32_t* __restrict rA = reinterpret_cast<uint32_t*>(a.allpass[bank].ring);
        uint32_t* __restrict rB = reinterpret_cast<uint32_t*>(b.allpass[bank].ring);
        uint32_t* __restrict rC = reinterpret_cast<uint32_t*>(c.allpass[bank].ring);
        Word iA = a.allpass[bank].in >> 2, oA = a.allpass[bank].out >> 2; const Word lA = a.allpass[bank].length >> 2;
        Word iB = b.allpass[bank].in >> 2, oB = b.allpass[bank].out >> 2; const Word lB = b.allpass[bank].length >> 2;
        Word iC = c.allpass[bank].in >> 2, oC = c.allpass[bank].out >> 2; const Word lC = c.allpass[bank].length >> 2;
        float32x4_t last = {a.allpass[bank].last, b.allpass[bank].last, c.allpass[bank].last, 0.0f};
        for (unsigned i = 0; i < 160; ++i) {
            const float32x4_t old = last;
            const float32x4_t inp = vfmaq_f32(combSum[i], vColor, old);
            const float32x4_t res = vnegq_f32(vfmaq_f32(vnegq_f32(old), vColor, inp));
            stepD3(rA, iA, oA, lA, rB, iB, oB, lB, rC, iC, oC, lC, last, inp);
            combSum[i] = res;
        }
        a.allpass[bank].in = iA << 2; a.allpass[bank].out = oA << 2; a.allpass[bank].last = vgetq_lane_f32(last, 0);
        b.allpass[bank].in = iB << 2; b.allpass[bank].out = oB << 2; b.allpass[bank].last = vgetq_lane_f32(last, 1);
        c.allpass[bank].in = iC << 2; c.allpass[bank].out = oC << 2; c.allpass[bank].last = vgetq_lane_f32(last, 2);
    }

    // Bank 2 + lowpass + final wet/dry mix + 4-sample NEON transpose & BE int32 store.
    {
        uint32_t* __restrict rA = reinterpret_cast<uint32_t*>(a.allpass[2].ring);
        uint32_t* __restrict rB = reinterpret_cast<uint32_t*>(b.allpass[2].ring);
        uint32_t* __restrict rC = reinterpret_cast<uint32_t*>(c.allpass[2].ring);
        Word iA = a.allpass[2].in >> 2, oA = a.allpass[2].out >> 2; const Word lA = a.allpass[2].length >> 2;
        Word iB = b.allpass[2].in >> 2, oB = b.allpass[2].out >> 2; const Word lB = b.allpass[2].length >> 2;
        Word iC = c.allpass[2].in >> 2, oC = c.allpass[2].out >> 2; const Word lC = c.allpass[2].length >> 2;
        float32x4_t last = {a.allpass[2].last, b.allpass[2].last, c.allpass[2].last, 0.0f};
        float32x4_t low = {readFloat(a.lowpass), readFloat(b.lowpass), readFloat(c.lowpass), 0.0f};
        float32x4_t fin = {a.finalMix, b.finalMix, c.finalMix, 0.0f};
        const float32x4_t vDamp  = {a.damping, b.damping, c.damping, 0.0f};
        const float32x4_t vWet   = {a.wet, b.wet, c.wet, 0.0f};
        const float32x4_t vDry   = {a.dry, b.dry, c.dry, 0.0f};
        const float32x4_t vScale = {a.scale, b.scale, c.scale, 0.0f};
        const uint32x4_t vNanVal = vdupq_n_u32(0x80000000u);

        auto runFinal = [&](unsigned idx) __attribute__((always_inline)) -> float32x4_t {
            low = vfmaq_f32(vmulq_f32(combSum[idx], vScale), vDamp, low);
            const float32x4_t old = last;
            const float32x4_t inp = vfmaq_f32(low, vColor, old);
            const float32x4_t res = vnegq_f32(vfmaq_f32(vnegq_f32(old), vColor, inp));
            stepD3(rA, iA, oA, lA, rB, iB, oB, lB, rC, iC, oC, lC, last, inp);
            fin = vfmaq_f32(vmulq_f32(vDry, drySamp[idx]), vWet, res);
            return fin;
        };
        for (unsigned i = 0; i < 160; i += 4) {
            const float32x4_t o0 = runFinal(i + 0);
            const float32x4_t o1 = runFinal(i + 1);
            const float32x4_t o2 = runFinal(i + 2);
            const float32x4_t o3 = runFinal(i + 3);
            // 4x4 transpose back to {o0..o3} per channel A, B, C
            const float32x4_t t0 = vtrn1q_f32(o0, o1);
            const float32x4_t t1 = vtrn2q_f32(o0, o1);
            const float32x4_t t2 = vtrn1q_f32(o2, o3);
            const float32x4_t t3 = vtrn2q_f32(o2, o3);
            const float32x4_t vOA = vcombine_f32(vget_low_f32(t0), vget_low_f32(t2));
            const float32x4_t vOB = vcombine_f32(vget_low_f32(t1), vget_low_f32(t3));
            const float32x4_t vOC = vcombine_f32(vget_high_f32(t0), vget_high_f32(t2));
            const uint32x4_t uOA = vbslq_u32(vceqq_f32(vOA, vOA), vreinterpretq_u32_s32(vcvtq_s32_f32(vOA)), vNanVal);
            const uint32x4_t uOB = vbslq_u32(vceqq_f32(vOB, vOB), vreinterpretq_u32_s32(vcvtq_s32_f32(vOB)), vNanVal);
            const uint32x4_t uOC = vbslq_u32(vceqq_f32(vOC, vOC), vreinterpretq_u32_s32(vcvtq_s32_f32(vOC)), vNanVal);
            vst1q_u8(reinterpret_cast<uint8_t*>(sA + i), vrev32q_u8(vreinterpretq_u8_u32(uOA)));
            vst1q_u8(reinterpret_cast<uint8_t*>(sB + i), vrev32q_u8(vreinterpretq_u8_u32(uOB)));
            vst1q_u8(reinterpret_cast<uint8_t*>(sC + i), vrev32q_u8(vreinterpretq_u8_u32(uOC)));
        }
        a.finalMix = vgetq_lane_f32(fin, 0); b.finalMix = vgetq_lane_f32(fin, 1); c.finalMix = vgetq_lane_f32(fin, 2);
        a.allpass[2].in = iA << 2; a.allpass[2].out = oA << 2; a.allpass[2].last = vgetq_lane_f32(last, 0);
        b.allpass[2].in = iB << 2; b.allpass[2].out = oB << 2; b.allpass[2].last = vgetq_lane_f32(last, 1);
        c.allpass[2].in = iC << 2; c.allpass[2].out = oC << 2; c.allpass[2].last = vgetq_lane_f32(last, 2);
        writeFloat(a.lowpass, vgetq_lane_f32(low, 0));
        writeFloat(b.lowpass, vgetq_lane_f32(low, 1));
        writeFloat(c.lowpass, vgetq_lane_f32(low, 2));
    }
    for (auto& d : a.comb) finish(d); for (auto& d : a.allpass) finish(d);
    for (auto& d : b.comb) finish(d); for (auto& d : b.allpass) finish(d);
    for (auto& d : c.comb) finish(d); for (auto& d : c.allpass) finish(d);
}
#endif
} // namespace rt::native_reverb
