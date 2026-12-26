#pragma once
#include <algorithm>
#include "handled.h"
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <stdexcept>
#include <string>
namespace diskann::fusion {
inline bool option(const char* name, const char* enabled) {
    const auto v = std::getenv(name);
    if (!v || !std::strcmp(v,"0")) return false;
    if (!std::strcmp(v,enabled)) return true;
    throw std::invalid_argument(std::string(name)+" expects 0 or "+enabled);
}
// Only candidates still in L may be promoted. Probe at most the next
// three unexpanded nodes, keeping their PQ score and original parent.
// Leave the original head eligible unless pushed out by normal top-L insertion.
template<class Candidates, class Try>
bool try_near(Candidates &q, float reference, Try accept) {
    unsigned remaining = 3;
    for (auto i = q.first_unexpanded_index() + 1; i < q.size() && remaining; ++i) {
        auto &b = q[i];
        if (b.distance > reference * 1.05) break;
        if (b.expanded) continue;
        --remaining;
        if (b.nc_parent != UINT32_MAX && accept(i)) return true;
    }
    return false;
}
// The cutoff belongs to the completed ordinary expansion. An already
// issued node can leave L before completion and must not be looked at twice.
template<class Ids>
bool rejected(uint32_t id, const uint32_t* children, const float* scores,
              size_t n, float cutoff, const Ids& handled) {
    auto it=std::find(children,children+n,id);
    return it!=children+n && scores[it-children]>cutoff &&
           !handled.contains(id);
}

// The queue is full. Insertions can only improve its cutoff. Keep ties for
// the exact ID comparator and recheck candidates in their original order.
inline unsigned candidate_mask(const float *distances, unsigned count, float cutoff) {
#ifdef __AVX512F__
    const auto lanes = (1u << count) - 1;
    const auto ds = _mm512_maskz_loadu_ps(lanes, distances);
    return lanes & _mm512_cmp_ps_mask(ds, _mm512_set1_ps(cutoff), _CMP_NGT_UQ);
#else
    unsigned mask = 0;
    for (unsigned i = 0; i < count; ++i)
        if (!(distances[i] > cutoff)) mask |= 1u << i;
    return mask;
#endif
}

// Batch only previously unseen grandchildren. No recursion or vector reads.
template<class Seen>
size_t collect(const uint32_t* ids, size_t count, uint32_t* out, Seen& visited) {
    size_t n=0;
    for(size_t j=0;j<count;++j)
        if(visited.insert(ids[j]).second)out[n++]=ids[j];
    return n;
}
}
