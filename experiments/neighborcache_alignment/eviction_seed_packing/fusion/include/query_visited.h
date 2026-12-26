#pragma once

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <memory>
#include "fusion.h"
#include "tsl/robin_set.h"

#if defined(__x86_64__) && (defined(__GNUC__) || defined(__clang__))
#include <immintrin.h>
#endif

namespace diskann::fusion {

// One instance per SSD query scratch. Within a query we only insert, so once
// a bucket overflows it stays full and all later misses check the spill set.
class QueryVisited {
    struct alignas(64) Bucket {
        uint32_t ids[16];
    };
    static_assert(sizeof(Bucket) == 64);
    static constexpr unsigned bucket_bits = 14;
    static constexpr size_t bucket_count = size_t{1} << bucket_bits;
    std::unique_ptr<Bucket[]> buckets;
    tsl::robin_set<size_t> spill;
    bool dirty = false;

    static size_t index(uint32_t id) {
        return (id * 2654435769u) >> (32 - bucket_bits);
    }

#if defined(__x86_64__) && (defined(__GNUC__) || defined(__clang__))
    __attribute__((target("avx512f")))
    bool insert_bucket(uint32_t id) {
        auto *row = buckets[index(id)].ids;
        const auto ids = _mm512_load_si512(row);
        if (_mm512_cmpeq_epi32_mask(ids, _mm512_set1_epi32(id)))
            return false;
        const unsigned empty = _mm512_cmpeq_epi32_mask(ids, _mm512_set1_epi32(-1));
        if (!empty)
            return spill.insert(id).second;
        row[__builtin_ctz(empty)] = id;
        dirty = true;
        return true;
    }
#endif

  public:
    static bool supported() {
#if defined(__x86_64__) && (defined(__GNUC__) || defined(__clang__))
        return __builtin_cpu_supports("avx512f");
#else
        return false;
#endif
    }

    explicit QueryVisited(bool enabled = option("MERIT_FAST_VISITED", "1")) {
        if (enabled && supported()) {
            buckets.reset(new Bucket[bucket_count]);
            dirty = true;
            clear();
        }
    }

    bool accelerated() const { return bool(buckets); }
    void reserve(size_t n) { spill.reserve(n); }
    void clear() {
        spill.clear();
        // Scratch is reset both at checkout and on return to the pool.
        if (dirty) {
            std::memset(buckets.get(), 0xff, bucket_count * sizeof(Bucket));
            dirty = false;
        }
    }

    void prefetch(const uint32_t *ids, size_t n) const {
#if defined(__x86_64__) && (defined(__GNUC__) || defined(__clang__))
        if (buckets)
            for (size_t j = 0; j < n; ++j)
                __builtin_prefetch(&buckets[index(ids[j])], 1, 3);
#endif
    }

    // Match the insert(...).second interface used by both expansion paths.
    struct Result { bool second; };
    Result insert(uint32_t id) {
#if defined(__x86_64__) && (defined(__GNUC__) || defined(__clang__))
        // All-ones marks an empty slot. Keep that ID in the exact set.
        if (buckets && id != UINT32_MAX)
            return {insert_bucket(id)};
#endif
        return {spill.insert(id).second};
    }
};

} // namespace diskann::fusion
