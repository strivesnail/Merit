#pragma once
#include <array>
#include <boost/heap/d_ary_heap.hpp>
#include <cstdint>
#include <optional>
#include <unordered_map>
#include <utility>

namespace diskann {
// Historical priority is (node heat, M slot). The two heap directions reverse
// both fields. Handles allow score changes and slot recycling without tombstones.
template <class Compare> class SeedHeatHeap {
public:
    using Rank = std::pair<uint16_t, uint32_t>;
private:
    using Heap = boost::heap::d_ary_heap<Rank, boost::heap::arity<2>,
        boost::heap::mutable_<true>, boost::heap::compare<Compare>>;
    std::array<Heap, 4> heaps;
    std::unordered_map<uint32_t, typename Heap::handle_type> handles;
public:
    void put(uint32_t slot, uint16_t score) {
        auto &heap = heaps[slot % heaps.size()];
        Rank rank{score, slot};
        auto it = handles.find(slot);
        if (it == handles.end())
            handles.emplace(slot, heap.push(rank));
        else if (*it->second != rank)
            heap.update(it->second, rank);
    }
    void erase(uint32_t slot) {
        auto it = handles.find(slot);
        if (it != handles.end()) {
            heaps[slot % heaps.size()].erase(it->second);
            handles.erase(it);
        }
    }
    std::optional<Rank> top() const {
        std::optional<Rank> best;
        for (const auto &heap : heaps)
            if (!heap.empty() && (!best || Compare{}(*best, heap.top())))
                best = heap.top();
        return best;
    }
    size_t size() const { return handles.size(); }
};
}
