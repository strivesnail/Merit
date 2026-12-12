#pragma once
#include <algorithm>
#include <array>
#include <cstdint>
#include <stdexcept>
#include <vector>

namespace diskann {
template<class SeedRef, unsigned MaxSlots>
class SeedPagePacker {
    struct Page {
        unsigned used = 0, payload = 0;
        std::array<uint32_t, MaxSlots> ids{};
        std::vector<SeedRef> fragments;

        bool contains(uint32_t id) const {
            return std::find(ids.begin(), ids.begin() + used, id) != ids.begin() + used;
        }
        unsigned extra_bytes(SeedRef seed, unsigned count) const {
            unsigned extra=0;
            for(unsigned i=0; i<count; ++i) if(!contains(seed->ids[i])) extra+=seed->list_bytes[i];
            return extra;
        }
        unsigned combined_size(SeedRef seed, unsigned count) const {
            unsigned size = used;
            for (unsigned i = 0; i < count; ++i)
                size += !contains(seed->ids[i]);
            return size;
        }
        bool has_query(uint64_t query) const {
            return std::any_of(fragments.begin(), fragments.end(),
                               [query](SeedRef f) { return f->origin_query == query; });
        }
        template<class Emit>
        void flush(Emit& emit) {
            emit(fragments, used);
            fragments.clear();
            used = 0; payload = 0;
        }
    };
    const unsigned capacity;
    std::array<Page, 2> pages;
public:
    explicit SeedPagePacker(unsigned slots) : capacity(slots) {
        if (!slots || slots > MaxSlots) throw std::invalid_argument("invalid packing capacity");
        for (auto& page : pages) page.fragments.reserve(slots);
    }

    template<class Emit>
    void push(SeedRef seed, unsigned count, Emit&& emit) {
        if (!count || count > capacity) throw std::invalid_argument("invalid seed fragment size");
        Page* selected = nullptr;
        bool best_same_query = false;
        unsigned best_size = 0;
        for (auto& page : pages) {
            unsigned size = page.combined_size(seed, count);
            if (size > capacity || page.payload+page.extra_bytes(seed,count)>4096-64) continue;
            bool same_query = page.has_query(seed->origin_query);
            if (!selected || same_query > best_same_query ||
                (same_query == best_same_query && size > best_size)) {
                selected = &page;
                best_same_query = same_query;
                best_size = size;
            }
        }
        if (!selected) {
            selected = pages[0].used >= pages[1].used ? &pages[0] : &pages[1];
            selected->flush(emit);
        }
        selected->payload += selected->extra_bytes(seed,count);
        selected->fragments.push_back(seed);
        for (unsigned i = 0; i < count; ++i) {
            if (!selected->contains(seed->ids[i]))
                selected->ids[selected->used++] = seed->ids[i];
        }
        if (selected->used == capacity) selected->flush(emit);
    }
    template<class Emit>
    void finish(Emit&& emit) {
        for (auto& page : pages)
            if (page.used) page.flush(emit);
    }
    bool empty() const { return pages[0].fragments.empty() && pages[1].fragments.empty(); }
};
}
