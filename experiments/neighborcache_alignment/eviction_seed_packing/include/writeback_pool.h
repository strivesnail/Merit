#pragma once
#include <algorithm>
#include <cstdint>
#include <cstring>
#include <memory_resource>
#include <mutex>
#include <vector>

// One size and alignment per resource, primed before the timed query loop.
// The caller keeps its usual ownership semantics, including the shared_ptr control block.
class WritebackPool final : public std::pmr::memory_resource {
    const size_t capacity;
    std::mutex mutex;
    std::vector<void*> free_slots;
    char* storage = nullptr;
    size_t stride = 0, bytes_per_slot = 0, alignment = 0, checked_out = 0, peak = 0;
    uint64_t uses = 0, overflow = 0;
    void* do_allocate(size_t bytes, size_t align) override {
        std::lock_guard lock(mutex);
        if (!storage) {
            bytes_per_slot=bytes;
            alignment=align;
            stride=(bytes+align-1)/align*align;
            free_slots.reserve(capacity);
            storage=static_cast<char*>(std::pmr::new_delete_resource()->allocate(stride*capacity,align));
            std::memset(storage,0,stride*capacity);
            for(size_t i=0;i<capacity;++i) free_slots.push_back(storage+i*stride);
        }
        if(bytes!=bytes_per_slot || align!=alignment || free_slots.empty()) {
            ++overflow;
            return std::pmr::new_delete_resource()->allocate(bytes,align);
        }
        auto* slot=free_slots.back();
        free_slots.pop_back();
        ++uses;
        peak=std::max(peak,++checked_out);
        return slot;
    }
    void do_deallocate(void* p,size_t bytes,size_t align) override {
        const auto offset=reinterpret_cast<uintptr_t>(p)-reinterpret_cast<uintptr_t>(storage);
        if(offset>=stride*capacity) {
            std::pmr::new_delete_resource()->deallocate(p,bytes,align);
            return;
        }
        std::lock_guard lock(mutex);
        free_slots.push_back(p);
        --checked_out;
    }
    bool do_is_equal(const std::pmr::memory_resource& other)const noexcept override{return this==&other;}
public:
    explicit WritebackPool(size_t n):capacity(n){}
    ~WritebackPool(){if(storage)std::pmr::new_delete_resource()->deallocate(storage,stride*capacity,alignment);}
    void reset_warmup_counts(){uses=overflow=peak=0;}
    struct Stats {uint64_t uses,overflow,peak,bytes;};
    Stats stats(){std::lock_guard lock(mutex);return {uses,overflow,peak,stride*capacity};}
};
