#pragma once
#include "writeback_pool.h"
#include <algorithm>
#include <array>
#include <atomic>
#include <cstdint>
#include <cstring>
#include <boost/unordered/unordered_flat_map.hpp>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <unordered_map>
#include <vector>

namespace diskann
{
class NeighborCacheNodes
{
    WritebackPool evicted_records{2048};
    struct ReturnRecord {
        WritebackPool* pool=nullptr;
        size_t bytes=0;
        void operator()(char* p) const {pool->deallocate(p,bytes,alignof(std::max_align_t));}
    };
    struct Shard
    {
        struct Link { uint32_t id, previous, next; };
        std::vector<Link> links;
        uint32_t front=UINT32_MAX;
        std::mutex mutex;

        // The least recently used slot is immediately before the front.
        void prepend(uint32_t slot){
            if(front==UINT32_MAX){
                links[slot].previous=links[slot].next=slot;
            }else{
                const auto tail=links[front].previous;
                links[slot].previous=tail;
                links[slot].next=front;
                links[tail].next=slot;
                links[front].previous=slot;
            }
            front=slot;
        }
        void touch(uint32_t slot){
            if(slot==front)return;
            if(slot==links[front].previous){front=slot;return;}
            const auto link=links[slot];
            links[link.previous].next=link.next;
            links[link.next].previous=link.previous;
            prepend(slot);
        }
        // Entries exist only while a dirty page depends on this resident node.
        struct Watch {
            std::vector<uint64_t> pages;
            std::unique_ptr<char[],ReturnRecord> evicted_record{nullptr,ReturnRecord{}};
        };
        std::unordered_map<uint32_t, Watch> watchers;
        boost::unordered_flat_map<uint32_t,uint32_t> entries;
        std::vector<char> records;
        size_t capacity = 0;
    };
    std::array<Shard, 64> shards;
    const size_t width;
    size_t mask;
    std::unique_ptr<std::atomic<uint8_t>[]> counters;

    Shard &shard(uint32_t id)
    {
        return shards[((uint64_t(id) * 0x9e3779b97f4a7c15ULL) >> 32) & 63];
    }
    std::array<size_t, 2> buckets(uint32_t id) const
    {
        uint64_t h = uint64_t(id) * 0x9e3779b97f4a7c15ULL;
        h ^= h >> 29;
        size_t a = h & mask, b = (h >> 32) & mask;
        return {a, a == b ? ((a + 1) & mask) : b};
    }
    void update_filter(uint32_t id, int change)
    {
        for (auto pos : buckets(id))
        {
            auto &counter = counters[pos];
            auto old = counter.load(std::memory_order_relaxed);
            // Saturated buckets stay positive to avoid false negatives.
            while (old != UINT8_MAX &&
                   !counter.compare_exchange_weak(old, uint8_t(old + change), std::memory_order_release,
                                                  std::memory_order_relaxed))
            {
            }
        }
    }
    bool maybe_contains(uint32_t id) const
    {
        auto b = buckets(id);
        return counters[b[0]].load(std::memory_order_acquire) && counters[b[1]].load(std::memory_order_acquire);
    }

  public:
    NeighborCacheNodes(size_t capacity, size_t record_bytes) : width(record_bytes)
    {
        if (!capacity || !width || capacity > SIZE_MAX / width || capacity > SIZE_MAX / 16)
            throw std::invalid_argument("invalid node cache dimensions");
        auto* warm=evicted_records.allocate(width,alignof(std::max_align_t));
        evicted_records.deallocate(warm,width,alignof(std::max_align_t));
        evicted_records.reset_warmup_counts();
        size_t n = 2;
        while (n < capacity * 8)
            n *= 2;
        mask = n - 1;
        counters = std::make_unique<std::atomic<uint8_t>[]>(n);
        for (size_t i = 0; i < n; ++i)
            counters[i].store(0, std::memory_order_relaxed);
        for (size_t i = 0; i < shards.size(); ++i)
        {
            auto &s = shards[i];
            s.capacity = capacity / 64 + (i < capacity % 64);
            s.records.resize(width * s.capacity);
            if(s.capacity>UINT32_MAX)throw std::length_error("N-cache slot index exhausted");
            s.links.resize(s.capacity);
            s.entries.reserve(s.capacity+1);
        }
    }
    bool contains(uint32_t id)
    {
        if (!maybe_contains(id))
            return false;
        auto &s = shard(id);
        std::lock_guard lock(s.mutex);
        return s.entries.count(id) != 0;
    }
    bool lookup(uint32_t id, char *dst)
    {
        if (!maybe_contains(id))
            return false;
        auto &s = shard(id);
        std::lock_guard lock(s.mutex);
        auto it = s.entries.find(id);
        if (it == s.entries.end())
            return false;
        s.touch(it->second);
        std::memcpy(dst, s.records.data() + width * it->second, width);
        return true;
    }
    WritebackPool::Stats record_pool_stats(){return evicted_records.stats();}
    bool possible(uint32_t id) const { return maybe_contains(id); }
    bool watch(uint32_t id, uint64_t page)
    {
        auto& s = shard(id);
        std::lock_guard lock(s.mutex);
        if (!s.entries.count(id)) return false;
        s.watchers[id].pages.push_back(page);
        return true;
    }
    void copy_watched(uint32_t id, char* out) {
        auto& s=shard(id);
        std::lock_guard lock(s.mutex);
        const auto& watch=s.watchers.at(id);
        const char* src=watch.evicted_record ? watch.evicted_record.get()
                         : s.records.data()+s.entries.at(id)*width;
        std::memcpy(out,src,width);
    }
    void unwatch(uint32_t id, uint64_t page)
    {
        auto& s = shard(id);
        std::lock_guard lock(s.mutex);
        auto it = s.watchers.find(id);
        if (it == s.watchers.end()) return;
        auto& pages = it->second.pages;
        auto at = std::find(pages.begin(), pages.end(), page);
        if (at != pages.end()) { *at = pages.back(); pages.pop_back(); }
        if (pages.empty()) s.watchers.erase(it);
    }
    std::vector<uint64_t> pending_snapshot()
    {
        std::vector<uint64_t> result;
        for (auto& s : shards) {
            std::lock_guard lock(s.mutex);
            for (const auto& entry : s.watchers)
                result.insert(result.end(), entry.second.pages.begin(), entry.second.pages.end());
        }
        return result;
    }
    [[nodiscard]] std::vector<uint64_t> admit(uint32_t id, const char *src)
    {
        std::vector<uint64_t> evicted;
        auto &s = shard(id);
        if (!s.capacity)
            return {};
        std::lock_guard lock(s.mutex);
        auto it = s.entries.find(id);
        if (it != s.entries.end())
        {
            s.touch(it->second);
            return {};
        }
        size_t slot = s.entries.size();
        if (slot == s.capacity)
        {
            slot=s.links[s.front].previous;
            const uint32_t victim=s.links[slot].id;
            s.entries.emplace(id,static_cast<uint32_t>(slot));
            s.entries.erase(victim);
            s.links[slot].id=id;
            s.front=static_cast<uint32_t>(slot);
            update_filter(victim, -1);
            auto dependencies = s.watchers.find(victim);
            if (dependencies!=s.watchers.end()) {
                // Several concurrently evicted nodes may belong to the same pending page.
                // Keep each immutable record once until its last subscriber has assembled it.
                auto& watch=dependencies->second;
                if(!watch.evicted_record) {
                    auto* memory=static_cast<char*>(evicted_records.allocate(width,alignof(std::max_align_t)));
                    watch.evicted_record=decltype(watch.evicted_record)(memory,ReturnRecord{&evicted_records,width});
                    std::memcpy(watch.evicted_record.get(),s.records.data()+slot*width,width);
                }
                evicted=watch.pages;
            }
        }
        else
        {
            s.entries.emplace(id,static_cast<uint32_t>(slot));
            s.links[slot].id=id;
            s.prepend(static_cast<uint32_t>(slot));
        }
        std::memcpy(s.records.data() + slot * width, src, width);
        update_filter(id, 1);
        return evicted;
    }
};
} // namespace diskann
