// RL-NX: Stage 22a. Whole-buffer MusyX HI reverb, with explicit guest rounding.
// Algorithm and offsets verified against GSWE64 HandleReverb; AxioDL/musyx is CC0.
#pragma once
#include <cmath>
#include <cstdint>
#include <cstring>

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
    if (std::isnan(x) || double(x)<-2147483648.0) return 0x80000000u;
    if (double(x)>=2147483648.0) return 0x7fffffffu;
    return Word(int32_t(x));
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
    Word cIn0=j.comb[0].in, cOut0=j.comb[0].out; const Word cLen0=j.comb[0].length; float cLast0=j.comb[0].last;
    Word cIn1=j.comb[1].in, cOut1=j.comb[1].out; const Word cLen1=j.comb[1].length; float cLast1=j.comb[1].last;
    Word cIn2=j.comb[2].in, cOut2=j.comb[2].out; const Word cLen2=j.comb[2].length; float cLast2=j.comb[2].last;
    Word aIn0=j.allpass[0].in, aOut0=j.allpass[0].out; const Word aLen0=j.allpass[0].length; float aLast0=j.allpass[0].last;
    Word aIn1=j.allpass[1].in, aOut1=j.allpass[1].out; const Word aLen1=j.allpass[1].length; float aLast1=j.allpass[1].last;
    Word aIn2=j.allpass[2].in, aOut2=j.allpass[2].out; const Word aLen2=j.allpass[2].length; float aLast2=j.allpass[2].last;
    const float coeff0=j.coefficients[0], coeff1=j.coefficients[1], coeff2=j.coefficients[2];
    const float color=j.color, damping=j.damping, wet=j.wet, dry=j.dry, scale=j.scale;
    float finalMix = j.finalMix;
    auto stepDelay = [](uint32_t* __restrict ring, Word& in, Word& out, Word len, float& last, float input) -> float {
        storeFloatW(ring, in, input);
        const float next = loadFloatW(ring, out);
        in += 4; if (in == len) in = 0;
        out += 4; if (out == len) out = 0;
        last = next;
        return next;
    };
    auto stepAllpass = [&](uint32_t* __restrict ring, Word& in, Word& out, Word len, float& last, float x) -> float {
        const float old = last;
        const float input = madd(color, old, x);
        const float result = float(-std::fma(double(color), double(input), -double(old)));
        stepDelay(ring, in, out, len, last, input);
        return result;
    };
    if (!j.preCursor) {
        for(unsigned i=0;i<160;++i) {
            Word raw; std::memcpy(&raw, samples + i, 4);
            const float sample=float(int32_t(__builtin_bswap32(raw)));
            const float comb0=stepDelay(cRing0,cIn0,cOut0,cLen0,cLast0,madd(coeff0,cLast0,sample));
            const float comb1=stepDelay(cRing1,cIn1,cOut1,cLen1,cLast1,madd(coeff1,cLast1,sample));
            const float comb2=stepDelay(cRing2,cIn2,cOut2,cLen2,cLast2,madd(coeff2,cLast2,sample));
            float filtered=float(float(comb0+comb1)+comb2);
            filtered=stepAllpass(aRing0,aIn0,aOut0,aLen0,aLast0,filtered);
            filtered=stepAllpass(aRing1,aIn1,aOut1,aLen1,aLast1,filtered);
            low=madd(damping,low,float(filtered*scale));
            filtered=stepAllpass(aRing2,aIn2,aOut2,aLen2,aLast2,low);
            finalMix=madd(wet,filtered,float(dry*sample));
            const Word outW=__builtin_bswap32(truncate(finalMix));
            std::memcpy(samples + i, &outW, 4);
        }
    } else {
        uint8_t* preCursor = j.preCursor;
        uint8_t* preStore = j.preStore;
        const Word preNext = j.preNext;
        for(unsigned i=0;i<160;++i) {
            Word raw; std::memcpy(&raw, samples + i, 4);
            const float sample=float(int32_t(__builtin_bswap32(raw)));
            const float source=readFloat(preCursor);writeFloat(preCursor,sample);store(preStore,preNext);
            const float comb0=stepDelay(cRing0,cIn0,cOut0,cLen0,cLast0,madd(coeff0,cLast0,source));
            const float comb1=stepDelay(cRing1,cIn1,cOut1,cLen1,cLast1,madd(coeff1,cLast1,source));
            const float comb2=stepDelay(cRing2,cIn2,cOut2,cLen2,cLast2,madd(coeff2,cLast2,source));
            float filtered=float(float(comb0+comb1)+comb2);
            filtered=stepAllpass(aRing0,aIn0,aOut0,aLen0,aLast0,filtered);
            filtered=stepAllpass(aRing1,aIn1,aOut1,aLen1,aLast1,filtered);
            low=madd(damping,low,float(filtered*scale));
            filtered=stepAllpass(aRing2,aIn2,aOut2,aLen2,aLast2,low);
            finalMix=madd(wet,filtered,float(dry*sample));
            const Word outW=__builtin_bswap32(truncate(finalMix));
            std::memcpy(samples + i, &outW, 4);
        }
    }
    j.finalMix = finalMix;
    j.comb[0].in=cIn0; j.comb[0].out=cOut0; j.comb[0].last=cLast0;
    j.comb[1].in=cIn1; j.comb[1].out=cOut1; j.comb[1].last=cLast1;
    j.comb[2].in=cIn2; j.comb[2].out=cOut2; j.comb[2].last=cLast2;
    j.allpass[0].in=aIn0; j.allpass[0].out=aOut0; j.allpass[0].last=aLast0;
    j.allpass[1].in=aIn1; j.allpass[1].out=aOut1; j.allpass[1].last=aLast1;
    j.allpass[2].in=aIn2; j.allpass[2].out=aOut2; j.allpass[2].last=aLast2;
    for(auto& d:j.comb)finish(d);
    for(auto& d:j.allpass)finish(d);
    writeFloat(j.lowpass,low);
}
} // namespace rt::native_reverb
