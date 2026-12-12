#pragma once
#include <cstdint>
#include <cstdio>
#include <mutex>
namespace node_diag {
inline thread_local uint32_t query_id=UINT32_MAX;
enum Source { base, n_other, n_leaf, n_internal, pf_other, pf_leaf, pf_internal, d_leaf, d_internal, n_static, source_count };
inline std::mutex gate;
using Matrix=uint64_t[2][2][source_count];
inline Matrix table[10]{};
inline uint64_t sampled_queries[10]{};
inline bool sampled(){return query_id!=UINT32_MAX && query_id%32==11;}
inline void report(){
 for(unsigned w=0;w<10;++w)for(unsigned deep=0;deep<2;++deep)for(unsigned parent=0;parent<2;++parent){
   std::printf("node_role window=%u queries=%lu deep=%u parent=%u sources=",w,sampled_queries[w],deep,parent);
   for(auto v:table[w][deep][parent])std::printf("%lu,",v);
   std::puts("");
 }
}
}
