#pragma once
#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <iostream>
#include <list>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <vector>

namespace diskann {
class PrefetchQuotaLru {
public:
    enum Role : unsigned { Leaf, Internal };
    struct Slot { uint32_t number; uint64_t generation; Role role; };
    using Lease = std::shared_ptr<const Slot>;
    using Source = std::weak_ptr<const Slot>;
    using Counts = std::array<uint64_t,2>;
    struct Window {
        uint64_t start, end;
        unsigned old_leaf_tenths, new_leaf_tenths;
        Counts hits, page_samples, resident;
    };
    struct Snapshot { Counts resident, targets; bool monitoring; unsigned leaf_tenths; };
private:
    static constexpr unsigned shards = 64;
    using List = std::list<uint32_t>;
    struct Entry { Lease page; List::iterator at; };
    struct Shard {
        mutable std::mutex mu;
        std::array<List,2> lists;
        Counts hits{};
        Counts reads{}, shadow{}, from_read{}, members{};
    };
    const uint64_t capacity, period;
    mutable std::mutex control;
    std::condition_variable slot_released;
    std::atomic<unsigned> waiters{0};
    std::array<Shard,shards> partitions;
    std::vector<Entry> slots;
    Counts resident{}, samples{}, admitted{}, evicted{}, waited{};
    std::atomic<bool> monitoring{false};
    unsigned leaf_tenths = 0;
    Counts prefill_seeds{};
    uint64_t completed = 0, window_start = 0;
    uint32_t next = 0;
    std::vector<Window> windows;

    uint64_t leaf_target() const {
        if(!leaf_tenths)return 0;
        const uint64_t floor = (capacity+9)/10;
        return std::clamp((capacity*leaf_tenths+5)/10,floor,capacity-floor);
    }
    bool at_target() const { return next==capacity && resident[Leaf]==leaf_target(); }
    Role eviction_role(Role incoming) const {
        if(resident[Leaf]>leaf_target()) return Leaf;
        if(resident[Leaf]<leaf_target()) return Internal;
        return incoming;
    }
    void resume_if_ready() {
        if(!monitoring.load(std::memory_order_relaxed) && at_target()){
            window_start=completed;
            monitoring.store(true,std::memory_order_release);
        }
    }
    Lease install(Shard& s,uint32_t number,Lease page) {
        const Role role=page->role;
        auto& list=s.lists[role];
        list.push_front(number);
        slots[number]={page,list.begin()};
        ++resident[role]; ++admitted[role];
        if(next==capacity){
            leaf_tenths=std::clamp<uint64_t>((10*resident[Leaf]+capacity/2)/capacity,1,9);
            window_start=completed;
            monitoring.store(true,std::memory_order_release);
            std::cout<<"quota_first_full completed="<<completed<<" leaf_resident="<<resident[Leaf]
                     <<" internal_resident="<<resident[Internal]<<" leaf_tenths="<<leaf_tenths
                     <<" prefill_leaf_seeds="<<prefill_seeds[Leaf]<<" prefill_internal_seeds="
                     <<prefill_seeds[Internal]<<std::endl;
        }
        return page;
    }
    void finish_window() {
        // Freeze the 64 independent hit streams only at a window boundary.
        std::array<std::unique_lock<std::mutex>,shards> locks;
        Counts hits{};
        for(unsigned i=0;i<shards;++i) locks[i]=std::unique_lock(partitions[i].mu);
        for(auto& s:partitions){
            for(Role r:{Leaf,Internal}) hits[r]+=s.hits[r];
            s.hits={};
        }
        Counts reads{},shadow{},from{},members{};
        for(auto& s:partitions){
          for(Role r:{Leaf,Internal}){reads[r]+=s.reads[r];shadow[r]+=s.shadow[r];from[r]+=s.from_read[r];members[r]+=s.members[r];}
          s.reads={};s.shadow={};s.from_read={};s.members={};
        }
        std::printf("window_roles end=%lu reads=%lu,%lu shadow=%lu,%lu from_read=%lu,%lu members=%lu,%lu hits=%lu,%lu samples=%lu,%lu\n",completed,reads[0],reads[1],shadow[0],shadow[1],from[0],from[1],members[0],members[1],hits[0],hits[1],samples[0],samples[1]);
        unsigned old=leaf_tenths;
        if(samples[Leaf] && samples[Internal]){
            using Wide=unsigned __int128;
            Wide leaf=Wide(hits[Leaf])*samples[Internal];
            Wide internal=Wide(hits[Internal])*samples[Leaf];
            if(leaf>internal && leaf_tenths<9) ++leaf_tenths;
            if(internal>leaf && leaf_tenths>1) --leaf_tenths;
        }
        windows.push_back({window_start,completed,old,leaf_tenths,hits,samples,resident});
        samples={};
        window_start=completed;
        if(old!=leaf_tenths && !at_target())monitoring.store(false,std::memory_order_release);
    }
public:
    explicit PrefetchQuotaLru(size_t pages,uint64_t monitor_queries=500000)
        :capacity(pages),period(monitor_queries),slots(pages) {
        if(pages<2 || pages>=UINT32_MAX || !period || period>UINT32_MAX)
            throw std::invalid_argument("invalid quota capacity or window");
    }
    Lease admit(uint64_t generation,Role role) {
        std::unique_lock gate(control);
        if(next<capacity){
            auto number=next;
            auto page=std::make_shared<Slot>(Slot{number,generation,role});
            auto& shard=partitions[number%shards];
            std::lock_guard lock(shard.mu);
            ++next;
            return install(shard,number,std::move(page));
        }
        bool counted=false;
        for(;;){
            const Role victim=eviction_role(role);
            // Prefer the partition selected by the incoming generation. If its
            // candidate list is empty or pinned, try the same role in another.
            for(unsigned offset=0;offset<shards;++offset){
                auto& shard=partitions[(generation+offset)%shards];
                std::lock_guard lock(shard.mu);
                auto& list=shard.lists[victim];
                for(auto it=list.rbegin();it!=list.rend();++it){
                    auto n=*it;
                    auto& entry=slots[n];
                    if(entry.page.use_count()!=1) continue;
                    auto page=std::make_shared<Slot>(Slot{n,generation,role});
                    // Reuse the old list node in the incoming role, preserving the physical slot.
                    auto& dest=shard.lists[role];
                    dest.splice(dest.begin(),list,entry.at);
                    entry.page=page;
                    --resident[victim]; ++evicted[victim];
                    ++resident[role]; ++admitted[role];
                    resume_if_ready();
                    return page;
                }
            }
            if(!counted){++waited[role];counted=true;}
            ++waiters;
            // Write completions and completed read batches wake us promptly.
            // A short timed retry also covers temporary directory pins and a
            // release racing registration as a waiter.
            slot_released.wait_for(gate,std::chrono::milliseconds(2));
            --waiters;
        }
    }
    void io_released() {
        if(waiters.load(std::memory_order_relaxed))slot_released.notify_all();
    }
    Counts waited_admissions() const {std::lock_guard gate(control);return waited;}
    Lease pin(uint64_t id,uint64_t n) const {
        if(n>=capacity)return {};
        std::lock_guard lock(partitions[n%shards].mu);
        const auto& page=slots[n].page;
        return page && page->generation==id ? page : Lease{};
    }
    void observe(const Lease& page,int kind){
        if(!monitoring.load(std::memory_order_acquire))return;
        auto& shard=partitions[page->number%shards];std::lock_guard lock(shard.mu);
        if(monitoring.load(std::memory_order_acquire))++(kind ? shard.shadow : shard.reads)[page->role];
    }
    void hit(const Lease& page,bool prefetch,bool from_read=false,bool member=false) {
        if(!page)return;
        auto& shard=partitions[page->number%shards];
        std::lock_guard lock(shard.mu);
        auto& entry=slots[page->number];
        if(entry.page!=page)return;
        auto& list=shard.lists[page->role];
        list.splice(list.begin(),list,entry.at);
        if(prefetch && monitoring.load(std::memory_order_acquire)){
           ++shard.hits[page->role];shard.from_read[page->role]+=from_read;shard.members[page->role]+=member;
        }
    }
    void query_finished(size_t leaf_seeds=0,size_t internal_seeds=0) {
        std::lock_guard gate(control);
        ++completed;
        if(!leaf_tenths){prefill_seeds[Leaf]+=leaf_seeds;prefill_seeds[Internal]+=internal_seeds;}
        if(!monitoring.load(std::memory_order_relaxed))return;
        for(Role r:{Leaf,Internal})samples[r]+=resident[r];
        if(completed-window_start==period)finish_window();
    }
    Snapshot stats() const {
        std::lock_guard gate(control);
        return {resident,{leaf_target(),leaf_tenths ? capacity-leaf_target() : 0},monitoring.load(),leaf_tenths};
    }
    std::vector<Window> history() const { std::lock_guard gate(control);return windows; }
    void report() const {
        std::lock_guard gate(control);
        for(const auto& w:windows)
            std::cout<<"quota_monitor begin="<<w.start<<" end="<<w.end<<" previous_leaf_tenths="<<w.old_leaf_tenths
                     <<" next_leaf_tenths="<<w.new_leaf_tenths<<" leaf_hits="<<w.hits[Leaf]
                     <<" internal_hits="<<w.hits[Internal]<<" leaf_page_samples="<<w.page_samples[Leaf]
                     <<" internal_page_samples="<<w.page_samples[Internal]<<" leaf_resident="<<w.resident[Leaf]
                     <<" internal_resident="<<w.resident[Internal]<<'\n';
        for(Role r:{Leaf,Internal}){
            if(resident[r]!=admitted[r]-evicted[r])throw std::logic_error("dual LRU census mismatch");
            std::cout<<"quota_role="<<(r==Leaf?"leaf":"internal")<<" target="
                     <<(r==Leaf?leaf_target():capacity-leaf_target())<<" resident="<<resident[r]
                     <<" admitted="<<admitted[r]<<" evicted="<<evicted[r]<<" waited_admissions="<<waited[r]<<'\n';
        }
    }
};
}
