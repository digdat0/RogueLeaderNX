// RL-NX: Stage 24. Whole-array vector kernels; workers use host spans and local matrices only.
#pragma once
#include "native_fifo.h"
namespace rt::native_vectors {
using Matrix=std::array<float,12>;
inline float roundedFma(float a,float b,float c){return float(std::fma(double(a),double(b),double(c)));}
inline Matrix objectMatrix(const uint8_t* source) {
    Matrix m{};const float scale=native_fifo::real(native_fifo::load(source+64));
    for(unsigned row=0;row<3;++row){for(unsigned col=0;col<3;++col)m[4*row+col]=float(native_fifo::real(native_fifo::load(source+4*(row+col*3)))*scale);m[4*row+3]=native_fifo::real(native_fifo::load(source+36+row*4));}
    return m;
}
// RL-NX: Preserve each single-precision product and subtraction in the original general inverse.
inline Matrix inverse(const Matrix& m,float unit) {
    Matrix out{};
    const float a0=float(float(m[5]*m[10])-float(m[9]*m[6]));
    const float a1=-float(float(m[4]*m[10])-float(m[8]*m[6]));
    const float a2=float(float(m[4]*m[9])-float(m[8]*m[5]));
    const float det=float(float(m[2]*a2)+float(float(m[0]*a0)+float(m[1]*a1)));
    const float inv=float(unit/det),negative=-inv;
    out[0]=float(inv*a0);out[4]=float(inv*a1);out[8]=float(inv*a2);
    out[1]=float(negative*float(float(m[1]*m[10])-float(m[9]*m[2])));
    out[5]=float(inv*float(float(m[0]*m[10])-float(m[8]*m[2])));
    out[9]=float(negative*float(float(m[0]*m[9])-float(m[8]*m[1])));
    out[2]=float(inv*float(float(m[1]*m[6])-float(m[5]*m[2])));
    out[6]=float(negative*float(float(m[0]*m[6])-float(m[4]*m[2])));
    out[10]=float(inv*float(float(m[0]*m[5])-float(m[4]*m[1])));
    for(unsigned row=0;row<3;++row)out[4*row+3]=float(float(float(-m[3]*out[4*row])-float(m[7]*out[4*row+1]))-float(m[11]*out[4*row+2]));
    return out;
}
inline std::array<float,3> transform(const Matrix& m,const std::array<float,3>& v) {
    std::array<float,3> out;
    for(unsigned row=0;row<3;++row) {
        const float first=roundedFma(v[2],m[row*4+2],float(v[0]*m[row*4]));
        const float second=roundedFma(1.0f,m[row*4+3],float(v[1]*m[row*4+1]));
        out[row]=float(first+second);
    }
    return out;
}
struct TransformBatch {uint8_t* vectors;Matrix first,second;};
inline void transformRange(void* pointer,uint32_t begin,uint32_t end) {
    auto& j=*static_cast<TransformBatch*>(pointer);
    for(uint32_t i=begin;i<end;++i) {
        auto* p=j.vectors+12*i;std::array<float,3> v;
        for(unsigned n=0;n<3;++n)v[n]=native_fifo::real(native_fifo::load(p+4*n));
        const auto out=transform(j.second,transform(j.first,v));
        for(unsigned n=0;n<3;++n){auto word=__builtin_bswap32(native_fifo::bits(out[n]));std::memcpy(p+4*n,&word,4);}
    }
}
// RL-NX: Keep the original three Newton refinements and its double dot-product order.
inline double length(const std::array<float,3>& v,double three,double half,double zero) {
    const double x=v[0],y=v[1],z=v[2];
    double sum=std::fma(z,z,std::fma(y,y,x*x));
    if(sum==zero)return sum;
    double reciprocal=1.0/std::sqrt(sum);
    for(unsigned n=0;n<3;++n){const double square=reciprocal*reciprocal;reciprocal=reciprocal*half;reciprocal=reciprocal*(-std::fma(sum,square,-three));}
    return sum*reciprocal;
}
} // namespace rt::native_vectors
