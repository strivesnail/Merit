#pragma once
#ifdef __AVX512F__
#include <immintrin.h>
#endif
#include <cstdint>
#include <cstring>
#include "tsl/robin_set.h"
namespace diskann::fusion {
// Per-query set, distinct from the (much larger) visited-neighbor set.
// Only equality is observable. Overflow and the sentinel remain exact.
class Handled {
#ifdef __AVX512F__
    alignas(64) uint32_t rows[512][16];
#endif
    tsl::robin_set<uint32_t> spill;
    static unsigned index(uint32_t id) { return (id * 2654435769u) >> 23; }
public:
#ifdef __AVX512F__
    Handled(){ std::memset(rows, 0xff, sizeof rows); }
    bool contains(uint32_t id) const {
        if (id == UINT32_MAX) return spill.count(id);
        const auto row = _mm512_load_si512(rows[index(id)]);
        if (_mm512_cmpeq_epi32_mask(row,_mm512_set1_epi32(id))) return true;
        return !_mm512_cmpeq_epi32_mask(row,_mm512_set1_epi32(-1)) && spill.count(id);
    }
    void push_back(uint32_t id) {
        if (id != UINT32_MAX) {
            auto *p = rows[index(id)];
            const auto row = _mm512_load_si512(p);
            if (_mm512_cmpeq_epi32_mask(row,_mm512_set1_epi32(id))) return;
            const unsigned free = _mm512_cmpeq_epi32_mask(row,_mm512_set1_epi32(-1));
            if (free) { p[__builtin_ctz(free)] = id; return; }
        }
        spill.insert(id);
    }
#else
    bool contains(uint32_t id) const { return spill.count(id); }
    void push_back(uint32_t id) { spill.insert(id); }
#endif
};
}
