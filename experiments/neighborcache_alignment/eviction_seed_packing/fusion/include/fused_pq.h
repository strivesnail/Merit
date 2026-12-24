#pragma once
#include <cstddef>
#include <cstdint>
#include <cstring>

namespace diskann::fusion {
#if defined(__GNUC__) && !defined(__clang__)
#pragma GCC push_options
#pragma GCC optimize ("no-associative-math")
#endif
template<unsigned B>
inline void group40(const uint8_t* codes,const float* table,float* out) {
    float sum[B]={};
    for(unsigned c=0;c<40;++c){
        const float* t=table+c*256;
        #pragma GCC unroll 16
        for(unsigned i=0;i<B;++i)sum[i]+=t[codes[i*40+c]];
    }
    std::memcpy(out,sum,sizeof(sum));
}
template<unsigned B, bool Prefetch=true>
inline void score40(const uint32_t* ids, size_t n,const uint8_t* data,const float* table,uint8_t* scratch,float* out) {
    if constexpr (Prefetch) {
        for(size_t i=0;i<n;++i) {
            const auto* p=data+size_t(ids[i])*40;
            __builtin_prefetch(p,0,3);
            __builtin_prefetch(p+39,0,3);
        }
    }
    for(size_t i=0;i<n;++i)std::memcpy(scratch+i*40,data+size_t(ids[i])*40,40);
    size_t i=0;
    for(;i+B<=n;i+=B)group40<B>(scratch+i*40,table,out+i);
    for(;i<n;++i)group40<1>(scratch+i*40,table,out+i);
}
#if defined(__GNUC__) && !defined(__clang__)
#pragma GCC pop_options
#endif
}
