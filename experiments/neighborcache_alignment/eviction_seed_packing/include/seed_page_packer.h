#pragma once

#include <algorithm>
#include <array>
#include <cstdint>
#include <stdexcept>
#include <vector>

namespace diskann {

// Each incoming seed fragment has distinct, immutable member IDs. The caller
// serializes push and finish in eviction order.
template<class SeedRef, unsigned MaxSlots>
class SeedPagePacker {
    const unsigned capacity;
    unsigned used = 0;
    std::array<uint32_t, MaxSlots> ids;
    std::vector<SeedRef> open;

    bool contains(uint32_t id) const {
        return std::find(ids.begin(), ids.begin() + used, id) != ids.begin() + used;
    }

    bool fits(SeedRef seed, unsigned count) const {
        if (count <= capacity - used) return true;
        unsigned needed = used;
        for (unsigned i = 0; i < count; ++i) {
            if (!contains(seed->ids[i]) && ++needed > capacity) return false;
        }
        return true;
    }

    template<class Emit>
    void flush(Emit& emit) {
        emit(open, used);
        open.clear();
        used = 0;
    }

public:
    explicit SeedPagePacker(unsigned slots) : capacity(slots) {
        if (!slots || slots > MaxSlots) throw std::invalid_argument("invalid packing capacity");
        open.reserve(slots);
    }

    template<class Emit>
    void push(SeedRef seed, unsigned count, Emit&& emit) {
        if (!count || count > capacity) throw std::invalid_argument("invalid seed fragment size");
        if (!fits(seed, count)) flush(emit);

        open.push_back(seed);
        for (unsigned i = 0; i < count; ++i) {
            if (!contains(seed->ids[i])) ids[used++] = seed->ids[i];
        }
        if (used == capacity) flush(emit);
    }

    template<class Emit>
    void finish(Emit&& emit) {
        if (used) flush(emit);
    }

    bool empty() const { return open.empty(); }
};
}
