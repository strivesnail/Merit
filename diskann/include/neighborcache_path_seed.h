#include "nrole_diag.h"
#pragma once
#include "neighborcache_nodes.h"
#include "seed_page_packer.h"
#include "prefetch_quota_lru.h"
#include "residual_probe.h"
#include "rotation_trial.h"
#include "aligned_file_reader.h"
#include <algorithm>
#include <array>
#include <atomic>
#include <boost/atomic.hpp>
#include <boost/unordered/unordered_flat_map.hpp>
#include <condition_variable>
#include <cstring>
#include <deque>
#include <fcntl.h>
#include <future>
#include <iostream>
#include <libaio.h>
#include <list>
#include <memory>
#include <mutex>
#include <shared_mutex>
#include <thread>
#include <unordered_map>
#include <vector>
#include <unistd.h>

namespace diskann {
inline void neighborcache_pin_background_thread()
{
#ifndef _WINDOWS
    const char *spec = std::getenv("NEIGHBORCACHE_BG_CPUS");
    if (spec == nullptr || *spec == '\0')
        return;
    std::vector<int> cpus;
    const char *p = spec;
    while (*p != '\0')
    {
        char *end = nullptr;
        const long lo = std::strtol(p, &end, 10);
        long hi = lo;
        if (end != nullptr && *end == '-')
            hi = std::strtol(end + 1, &end, 10);
        if (end == p)
            break;
        for (long c = lo; c <= hi; ++c)
            if (c >= 0 && c < CPU_SETSIZE)
                cpus.push_back(static_cast<int>(c));
        p = end;
        if (*p == ',')
            ++p;
        else if (*p != '\0')
            break;
    }
    if (cpus.empty())
        return;
    static std::atomic<int> next{0};
    const int cpu = cpus[static_cast<size_t>(next.fetch_add(1, std::memory_order_relaxed)) % cpus.size()];
    cpu_set_t set;
    CPU_ZERO(&set);
    CPU_SET(cpu, &set);
    if (pthread_setaffinity_np(pthread_self(), sizeof(set), &set) == 0)
        std::cout << "NEIGHBORCACHE pin background cpu=" << cpu << std::endl;
#endif
}


struct EvictionHits {
    std::array<unsigned,4> attempts{}, seeds{};
    unsigned direct=0;
};
inline thread_local EvictionHits eviction_hits;
class PathSeedCache {
    static constexpr unsigned block=4096, shards=64, packing_groups=256;
    struct alignas(block) Bytes { char data[block]{}; };
    struct Image { std::shared_ptr<Bytes> bytes; unsigned count=0; int worker=-1; PrefetchQuotaLru::Source source{}; };
    // Disk pages are immutable. Dirty images and in-flight futures live only
    // in the cache shard while a write or read is outstanding.
    struct Page {
        uint64_t pos : 56;
        uint64_t count : 8;
        std::array<uint32_t,30> ids;
        uint32_t owner() const { return ids[0]; }
    };
    // Chunks never move. A chunk and its address are installed under pack_mu
    // before any seed publishes a reference into it.
    class PhysicalDirectory {
        static constexpr unsigned chunk_bits=12;
        struct Chunk {
            std::array<Page,4096> pages;
            std::unique_ptr<uint64_t[]> storage_slots;
            std::array<std::atomic<uint64_t>,64> completed;
            Chunk(){for(auto& word:completed)word.store(0,std::memory_order_relaxed);}
        };
        using ChunkPtr=std::unique_ptr<Chunk>;
        std::array<std::unique_ptr<ChunkPtr[]>,64> levels;
        static unsigned level(uint64_t block){return 63-__builtin_clzll(block);}
        Chunk& chunk(uint64_t pos) const {
            uint64_t block=(pos>>chunk_bits)+1;
            unsigned l=level(block);
            return *levels[l][block-(uint64_t{1}<<l)];
        }
    public:
        bool bounded=false;
        uint64_t storage_slot(uint64_t pos) const {
            return bounded ? chunk(pos).storage_slots[pos%4096] : pos;
        }
        void assign_slot(uint64_t pos,uint64_t physical){
            chunk(pos).storage_slots[pos%4096]=physical;
        }
        Page& at(uint64_t pos) const {return chunk(pos).pages[pos%4096];}
        bool written(uint64_t pos) const {
            return (chunk(pos).completed[(pos%4096)/64].load(std::memory_order_acquire)>>(pos%64)) & 1;
        }
        void mark_written(uint64_t pos){
            chunk(pos).completed[(pos%4096)/64].fetch_or(uint64_t{1}<<(pos%64),std::memory_order_release);
        }
        void reserve_page(uint64_t pos){
            if(pos%4096) return;
            uint64_t block=(pos>>chunk_bits)+1;
            unsigned l=level(block);
            uint64_t first=uint64_t{1}<<l;
            if(block==first)levels[l]=std::make_unique<ChunkPtr[]>(first);
            auto next=std::make_unique<Chunk>();
            if(bounded)next->storage_slots=std::make_unique<uint64_t[]>(4096);
            levels[l][block-first]=std::move(next);
        }
    } physical;
    struct Fragment {
        uint32_t owner,index;
        uint64_t origin_query;
        bool frozen=false;
        bool internal=false;
        uint8_t watched=0,count=0;
        Image dirty;
        std::array<uint16_t,10> list_bytes{};
        std::array<uint32_t,10> ids;
        uint64_t token() const { return (uint64_t(owner)<<32)|index; }
        unsigned slot(uint32_t node) const {
            auto end=ids.begin()+count;
            auto it=std::find(ids.begin(),end,node);
            return it==end ? UINT32_MAX : unsigned(it-ids.begin());
        }
    };
    // A zero low bit tags an aligned, live Fragment pointer. A one tags
    // [disk page number | ten membership bits | 1]. Access under the seed lock.
    struct Ref {
        uint64_t bits;
        Ref()=default;
        explicit Ref(Fragment* p):bits(reinterpret_cast<uintptr_t>(p)){}
        Ref(uint64_t pos,unsigned mask):bits((pos<<31)|(uint64_t(mask)<<1)|1){}
        bool sealed() const {return (bits&1)!=0;}
        Fragment* fragment() const {return reinterpret_cast<Fragment*>(uintptr_t(bits));}
        uint64_t position() const {return bits>>31;}
        unsigned mask() const {return (bits>>1)&0x3fffffff;}
    };
    static_assert(sizeof(Ref)==8 && sizeof(uintptr_t)<=8 && alignof(Fragment)>=2);
    // Independent sleeping lock per seed. State 2 tells unlock to wake a waiter.
    class SeedMutex {
        boost::atomic<uint32_t> state{0};
    public:
        void lock(){
            uint32_t expected=0;
            if(state.compare_exchange_strong(expected,1,boost::memory_order_acquire))return;
            while(state.exchange(2,boost::memory_order_acquire)!=0)
                state.wait(2,boost::memory_order_relaxed);
        }
        void unlock(){
            if(state.exchange(0,boost::memory_order_release)==2)state.notify_one();
        }
    };
    // Most seeds start with one fragment. Store it inline until a second
    // fragment arrives. Spill arrays grow at powers of two under the seed lock.
    struct Seed {
        SeedMutex mu;
        uint32_t length=0;
        union { Ref first; Ref* spill; };
        Seed():first{}{}
        Seed(const Seed&)=delete;
        Seed& operator=(const Seed&)=delete;
        const Ref* begin() const {return length<=1?&first:spill;}
        const Ref* end() const {return begin()+length;}
        Ref& at(uint32_t index){
            if(index>=length)throw std::out_of_range("unknown seed fragment");
            return length==1?first:spill[index];
        }
        void append_ref(Fragment* fragment){
            if(length==UINT32_MAX)throw std::length_error("too many seed fragments");
            if(!length)first=Ref(fragment);
            else if((length&(length-1))==0){
                auto next=std::make_unique<Ref[]>(2*size_t(length));
                std::copy_n(begin(),length,next.get());
                next[length]=Ref(fragment);
                if(length>1)delete[] spill;
                spill=next.release();
            }else spill[length]=Ref(fragment);
            ++length;
        }
        ~Seed(){
            for(auto ref:*this)if(!ref.sealed())delete ref.fragment();
            if(length>1)delete[] spill;
        }
    };
    static_assert(sizeof(Seed)==16);
    struct Directory {
        static constexpr size_t block_size = 1024;
        std::shared_mutex mu;
        boost::unordered_flat_map<uint32_t,uint32_t> slots;
        std::vector<std::unique_ptr<Seed[]>> blocks;

        Seed& at(uint32_t slot) const {
            return blocks[slot / block_size][slot % block_size];
        }
        Seed* lookup(uint32_t id) const {
            auto it = slots.find(id);
            return it == slots.end() ? nullptr : &at(it->second);
        }
        // Called with the directory's exclusive lock. Seed objects stay at the
        // same address when the index rehashes or the block pointer array grows.
        Seed* get_or_create(uint32_t id) {
            if (auto* seed = lookup(id)) return seed;
            size_t next = slots.size();
            if (next > UINT32_MAX) throw std::length_error("seed directory exhausted");
            if (next / block_size == blocks.size())
                blocks.push_back(std::make_unique<Seed[]>(block_size));
            auto slot = static_cast<uint32_t>(next);
            slots.emplace(id,slot);
            return &at(slot);
        }
    };
    struct Key {
        uint64_t id;
        bool physical;
        bool operator==(Key b)const{return id==b.id && physical==b.physical;}
    };
    struct Hash { size_t operator()(Key k) const {return std::hash<uint64_t>{}(k.id)^(size_t(k.physical)<<23);} };
    static Key key(Page* p){return {p->pos,true};}
    static Key key(Fragment* f){return {f->token(),false};}
    struct Cache {
        std::mutex mu;
        size_t cap=0;
        std::list<Key> lru;
        struct Entry { Image image; std::list<Key>::iterator at; };
        boost::unordered_flat_map<Key,Entry,Hash> entries;
        void reserve(size_t n){cap=n;entries.reserve(n+1);}
        Image get_locked(Key k,unsigned slot){
            auto it=entries.find(k);
            if(it==entries.end() || it->second.image.count<=slot)return {};
            lru.splice(lru.begin(),lru,it->second.at); return it->second.image;
        }
        Image get(Key k,unsigned slot){std::lock_guard lock(mu);return get_locked(k,slot);}
        Image peek(Key k,unsigned count){
            std::lock_guard lock(mu);
            auto it=entries.find(k);
            return it!=entries.end() && it->second.image.count>=count ? it->second.image : Image{};
        }
        bool contains_prefix(Key k,unsigned count){
            std::lock_guard lock(mu);
            auto it=entries.find(k);
            return it!=entries.end() && it->second.image.count>=count;
        }
        void put(Key k,const Image& img){
            std::lock_guard lock(mu);auto it=entries.find(k);
            if(it!=entries.end()){
                if(it->second.image.count<=img.count)it->second.image=img;
                lru.splice(lru.begin(),lru,it->second.at);return;
            }
            if(entries.size()==cap){
                auto last=std::prev(lru.end());
                entries.emplace(k,Entry{img,last});
                entries.erase(*last);
                *last=k;
                lru.splice(lru.begin(),lru,last);
            }else{
                lru.push_front(k);
                try{entries.emplace(k,Entry{img,lru.begin()});}
                catch(...){lru.pop_front();throw;}
            }
        }
    };
    struct IOState {
        std::mutex mu;
        std::unordered_map<Page*,Image> dirty;
        std::unordered_map<Page*,PrefetchQuotaLru::Lease> pending_slots;
        std::unordered_map<Page*,std::shared_future<Image>> flights;
    };
    std::unique_ptr<PrefetchQuotaLru> role_lru;
    PrefetchQuotaLru::Lease pin_page(uint64_t id) const {
        return role_lru->pin(id,physical.storage_slot(id));
    }
    static constexpr uint64_t no_page=UINT64_MAX;
    static constexpr size_t history_words=1u<<20;
    std::unique_ptr<std::atomic<uint64_t>[]> history{new std::atomic<uint64_t>[history_words]{}};
    const bool remove_parent=std::getenv("MERIT_TRY_PARENT_DEDUP")!=nullptr;
    std::atomic<uint64_t> parent_served{0},parent_with_own_disk{0},eligible{0},omitted{0};
    struct Tracking { uint64_t observed=0,with_self=0; };
    struct Sample {std::mutex lock; std::unordered_map<uint64_t,Tracking> admitted;};
    std::array<Sample,64> follows;
    static uint64_t edge(uint32_t parent,uint32_t child){return (uint64_t(parent)<<32)|child;}
    static uint64_t mix(uint64_t v){
        v^=v>>30;v*=0xbf58476d1ce4e5b9ULL;v^=v>>27;v*=0x94d049bb133111ebULL;return v^(v>>31);
    }
    bool benefited(uint64_t h)const{
        return history[(h>>6)%history_words].load(std::memory_order_relaxed)&(uint64_t(1)<<(h%64));
    }
    void candidate(uint64_t key,uint64_t h){
        eligible.fetch_add(1,std::memory_order_relaxed);
        if(h>>56)return;
        auto& sample=follows[(h>>32)%64];std::lock_guard lock(sample.lock);
        sample.admitted.try_emplace(key);
    }
    void parent_hit(uint32_t parent,uint32_t child,bool own_disk){
        if(parent==child)return;
        parent_served.fetch_add(1,std::memory_order_relaxed);
        if(own_disk)parent_with_own_disk.fetch_add(1,std::memory_order_relaxed);
        uint64_t key=edge(parent,child),h=mix(key);
        if(!benefited(h))history[(h>>6)%history_words].fetch_or(uint64_t(1)<<(h%64),std::memory_order_relaxed);
        if(h>>56)return;
        auto& sample=follows[(h>>32)%64];std::lock_guard lock(sample.lock);
        auto it=sample.admitted.find(key);
        if(it!=sample.admitted.end()){++it->second.observed;it->second.with_self+=own_disk;}
    }
    bool classify_pages=false;
    std::atomic<uint64_t> internal_pages{0};
    std::array<IOState,shards> io_states;
    IOState& io_state(Page* page){return io_states[page->pos%shards];}
    WritebackPool write_images{2048};
    Directory dir[shards];
    std::unique_ptr<Cache[]> buffers;
    unsigned width, slots, graph_nodes_per_sector;

    std::vector<SeedPagePacker<Fragment*,30>> packers;
    std::atomic<uint64_t> next_query_group{0};
    std::mutex pack_mu;
    uint64_t full_pages=0,rollover_pages=0,final_pages=0,fragments=0,shared_pages=0,before_drain=0;
    std::array<uint64_t,31> occupancy{};
    std::array<int, 2> files{-1, -1};
    std::array<std::atomic<uint64_t>, 2> writes_per_disk{};
    int page_file(uint64_t page) const {
        return files[files[1] >= 0 ? (page & 1) : 0];
    }
    uint64_t page_offset(uint64_t page) const {
        return (files[1] >= 0 ? page >> 1 : page) * block;
    }
    void close_files() {
        for(int fd:base_vector_fd)if(fd>=0)::close(fd);
        for (int file : files) if (file >= 0) ::close(file);
    }
    std::atomic<uint64_t> allocated{0},writes{0},merge_reads{0},cross{0},flights{0};
    std::mutex queue_mu; std::condition_variable ready,space;
    struct Ticket {uint64_t sequence;Page* page;};
    std::array<std::deque<Ticket>,2> queues;
    uint64_t sequence=0;
    unsigned inflight[2]{};
    size_t queued_count() const {return queues[0].size()+queues[1].size();}
    int stripe(Page* p) const {return files[1]>=0 ? physical.storage_slot(p->pos)&1 : 0;}
    size_t queue_capacity=1024;
    size_t peak_queued=0;
    // Both producer submissions and writer retries hold queue_mu here.
    void push_locked(Page* page) {
        queues[stripe(page)].push_back({sequence++,page});
        peak_queued=std::max(peak_queued,queued_count());
        ready.notify_one();
    }
    std::atomic<int64_t> last_completion_ns{0};
    bool stopping=false;
    std::vector<std::thread> writers;
    std::atomic<bool> draining{false};
    std::atomic<uint64_t> final_requests{0},forwarded{0},logical_writes{0};
    void finish_writes() {
        if(draining.exchange(true))return;
        // All query producers have finished. Writers may still finish older versions.
        before_drain=allocated.load();
        if(nodes) {
            auto snapshot=nodes->pending_snapshot();
            for(auto token:snapshot) if(schedule_dirty(token,Trigger::Drain)) ++final_requests;
            if(pending.load()!=0) throw std::logic_error("incomplete N-cache writeback drain");
        }
        for(auto& packer:packers) pack_fragment(nullptr,packer);
        { std::lock_guard lock(queue_mu); stopping=true; }
        ready.notify_all();
        for(auto& writer : writers) writer.join();
        for(auto& item:vector_pending){
            if(item.second.halves!=1)throw std::logic_error("vector queue not drained");
            auto addr=adj_capacity+item.first;
            ssize_t n;do{n=pwrite(page_file(addr),item.second.bytes->data,block,page_offset(addr));}while(n<0 && errno==EINTR);
            if(n!=block)throw std::runtime_error("final vector write failed");
            ++vector_writes;++writes_per_disk[files[1]>=0 ? addr%2 : 0];
        }
        vector_pending.clear();
    }
    static unsigned shard(uint32_t n){n^=n>>16;n*=0x7feb352du;n^=n>>15;return n&(shards-1);}
    Cache& cache(uint32_t owner,int worker){return buffers[shard(owner)];}
    Seed* find(uint32_t id,bool create=false){
        if(id==UINT32_MAX)return nullptr;
        auto& d=dir[shard(id)];
        {std::shared_lock lock(d.mu);if(auto* seed=d.lookup(id))return seed;}
        if(!create)return nullptr;
        std::unique_lock lock(d.mu);return d.get_or_create(id);
    }
    std::array<int,2> base_vector_fd{-1,-1};
    std::atomic<uint64_t> vector_fallbacks{0};
    unsigned adj_slots=0;
    uint64_t adj_capacity=0,vector_capacity=0;
    struct VectorStage { std::shared_ptr<Bytes> bytes; unsigned halves=0; };
    std::mutex vector_mu;
    std::unordered_map<uint64_t,VectorStage> vector_pending;
    std::unordered_map<uint64_t,uint64_t> vector_jobs;
    std::atomic<uint64_t> vector_writes{0};
    void stage_vectors(uint64_t pos,const Bytes& data,unsigned n){
        uint64_t pair=pos/2;
        if(pair>=vector_capacity)return; // Immutable base graph supplies overflow vectors.
        std::lock_guard lock(vector_mu);
        auto& stage=vector_pending[pair];
        if(!stage.bytes)stage.bytes=std::make_shared<Bytes>();
        memcpy(stage.bytes->data+(pos%2)*adj_slots*coordinate_bytes,data.data,n*coordinate_bytes);
        if(++stage.halves==2)vector_jobs.emplace(pos,pair);
    }
    struct Op {Page* p;Image image;uint64_t vector_page=UINT64_MAX;};
    void transfer(io_context_t ctx,std::vector<Op>& ops,bool writing){
        for(size_t off=0;off<ops.size();off+=64){
            const size_t n=std::min<size_t>(64,ops.size()-off);
            struct iocb cb[64]; struct iocb* ptr[64]; struct io_event events[64];
            for(size_t i=0;i<n;++i){
                auto& o=ops[off+i];auto addr=o.vector_page==UINT64_MAX?physical.storage_slot(o.p->pos):adj_capacity+o.vector_page; auto offset=page_offset(addr); const int fd=page_file(addr);
                if(writing)io_prep_pwrite(&cb[i],fd,o.image.bytes->data,block,offset);
                else io_prep_pread(&cb[i],fd,o.image.bytes->data,block,offset);
                ptr[i]=&cb[i];
            }
            size_t done=0;
            while(done<n){
                long sent=io_submit(ctx,n-done,ptr+done);
                if(sent==-EINTR || sent==-EAGAIN)continue;
                if(sent<=0)throw std::runtime_error("path cache io_submit failed");
                long completed=0;
                bool short_io=false;
                while(completed<sent){
                    long nr=io_getevents(ctx,1,sent-completed,events,nullptr);
                    if(nr==-EINTR)continue;
                    if(nr<=0)throw std::runtime_error("path cache io_getevents failed");
                    for(long i=0;i<nr;i++) if(events[i].res!=block) short_io=true;
                    completed+=nr;
                }
                if(short_io)throw std::runtime_error("short path page I/O");
                done+=sent;
            }
        }
    }
    void enqueue(Page* p){
        residual::Scope sample_enqueue(residual::Enqueue);
        std::unique_lock lock(queue_mu);
        if (queue_capacity && queued_count()>=queue_capacity) {
            residual::Scope sample_full(residual::FullQueue);
            auto a=rotation_trial::now();
            space.wait(lock,[&]{return queued_count()<queue_capacity;});
            rotation_trial::queue_wait_ns+=rotation_trial::now()-a;
        }
        push_locked(p);
    }
    NeighborCacheNodes* nodes=nullptr;
    std::atomic<uint64_t> pending{0}, peak{0}, node_trigger{0}, missing_trigger{0};
    std::atomic<uint64_t> held{0}, merged_while_held{0}, missing_new{0}, missing_extension{0};
    std::atomic<uint64_t> checked_records{0};
    unsigned coordinate_bytes=0;
    bool validate_recipe=std::getenv("MERIT_CHECK_NCACHE_RECIPES")!=nullptr;
    void copy_members(Fragment* p,char* output){
        for(unsigned k=0;k<p->watched;++k) nodes->copy_watched(p->ids[k],output+width*k);
    }
    // Count on the query thread and merge only at the sparse sample points.
    std::atomic<uint64_t> sampled_n{0},sampled_ns{0},sampled_nodes{0};
    std::array<std::atomic<uint64_t>,202> assembly_hist{};
    std::atomic<uint64_t> rebuilt_for_write{0}, reused_for_write{0}, staged_for_write{0};
    std::atomic<uint64_t> sampled_batches{0}, sampled_write_ns{0}, sampled_batch_pages{0};
    Image materialize(Fragment* p,bool for_write=false){
        if(p->dirty.bytes) {if(for_write)++staged_for_write;return p->dirty;}
        if(!p->watched || p->watched!=p->dirty.count)
            throw std::logic_error("incomplete resident page recipe");
        auto cached=cache(p->owner,0).peek(key(p),p->watched);
        if(cached.bytes){if(for_write) ++reused_for_write;return cached;}
        static thread_local uint64_t rebuilt_seq=0;
        bool sample=for_write && ((rebuilt_seq++ & 511)==0);
        int64_t start=sample?residual::now_ns():0;
        auto buffer=for_write ? std::allocate_shared<Bytes>(std::pmr::polymorphic_allocator<Bytes>{&write_images}) : std::make_shared<Bytes>();
        Image img{std::move(buffer),p->watched,p->dirty.worker};
        copy_members(p,img.bytes->data);
        if(sample){
            auto ns=residual::now_ns()-start;
            ++sampled_n;sampled_ns+=ns;sampled_nodes+=p->watched;
            ++assembly_hist[std::min<uint64_t>(201,ns/1000)];
        }
        if(for_write) ++rebuilt_for_write;
        return img;
    }
    void forget(Fragment* p){
        for(unsigned k=0;k<p->watched;++k) nodes->unwatch(p->ids[k],p->token());
        p->watched=0;
    }
    std::mutex verify_mu;
    std::vector<std::pair<uint64_t,std::shared_ptr<Bytes>>> verify_on_disk;
    void audit_disk_samples(){
        Bytes observed;
        size_t verified=0;
        for(const auto& sample:verify_on_disk){
            if(role_lru && !pin_page(sample.first))continue;
            auto slot=physical.storage_slot(sample.first);
            ssize_t bytes;
            do {bytes=::pread(page_file(slot),observed.data,block,page_offset(slot));}
            while(bytes<0 && errno==EINTR);
            if(bytes!=block || std::memcmp(observed.data,sample.second->data,block))
                throw std::logic_error("packed disk contents differ from sealed image");
            ++verified;
        }
        std::cout<<"verified_disk_samples="<<verified<<std::endl;
    }
    void seal(const std::vector<Fragment*>& pieces,unsigned count,uint64_t position){
        if(pieces.empty() || !count || count>adj_slots) throw std::logic_error("invalid sealed page");
        auto* disk=&physical.at(position);
        auto bytes=std::allocate_shared<Bytes>(std::pmr::polymorphic_allocator<Bytes>{&write_images});
        unsigned occupied=0, cursor=64;
        Bytes vectors;
        auto offsets=reinterpret_cast<uint16_t*>(bytes->data);
        const auto role=pieces.front()->internal?PrefetchQuotaLru::Internal:PrefetchQuotaLru::Leaf;
        // Frozen fragments have a single packer owner. Lookup can still read
        // their immutable image under the seed lock until its reference switches.
        for(auto* piece:pieces){
            if(!piece->frozen || !piece->dirty.bytes)throw std::logic_error("invalid frozen seed");
            if(piece->internal!=pieces.front()->internal)
                throw std::logic_error("leaf and internal fragments on the same page");
            for(unsigned k=0;k<piece->count;++k){
                auto end=disk->ids.begin()+occupied;
                auto prior=std::find(disk->ids.begin(),end,piece->ids[k]);
                if(prior!=end)continue;
                if(occupied==count)throw std::logic_error("seed exceeds remaining space");
                disk->ids[occupied]=piece->ids[k];
                const char* raw=piece->dirty.bytes->data+width*k;
                unsigned size=piece->list_bytes[k];
                if(cursor+size>block || size<4)throw std::logic_error("split adjacency overflow");
                offsets[occupied]=cursor;
                memcpy(bytes->data+cursor,raw+coordinate_bytes,size);
                memcpy(vectors.data+occupied*coordinate_bytes,raw,coordinate_bytes);
                cursor+=size; ++occupied;
            }
        }
        stage_vectors(position,vectors,count);
        if(occupied!=count) throw std::logic_error("packed slot count mismatch");
        if(role==PrefetchQuotaLru::Internal)internal_pages.fetch_add(1,std::memory_order_relaxed);
        disk->pos=position;
        disk->count=count;
        PrefetchQuotaLru::Lease lease;
        if(role_lru){
            lease=role_lru->admit(position,role);
            physical.assign_slot(position,lease->number);
        }
        if(validate_recipe && (position%1024<2)){
            std::lock_guard lock(verify_mu);
            verify_on_disk.emplace_back(position,bytes);
        }
        Image img{bytes,count,-1,lease};
        auto& state=io_state(disk);
        {
            std::lock_guard lock(state.mu);
            state.dirty.emplace(disk,img);
            if(lease)state.pending_slots.emplace(disk,std::move(lease));
        }
        publish(disk,img,0);
        for(auto* piece:pieces){
            unsigned mask=0;
            for(unsigned k=0;k<piece->count;++k){
                auto end=disk->ids.begin()+count;
                auto it=std::find(disk->ids.begin(),end,piece->ids[k]);
                if(it==end)throw std::logic_error("missing packed slot");
                mask|=1u<<(it-disk->ids.begin());
            }
            auto* seed=find(piece->owner);
            std::lock_guard lock(seed->mu);
            auto& ref=seed->at(piece->index);
            if(ref.sealed() || ref.fragment()!=piece)throw std::logic_error("invalid fragment handoff");
            ref=Ref(position,mask);
            delete piece;
        }
        enqueue(disk);
    }
    enum class Trigger { Eviction, Direct, Drain };
    uint64_t drain_pushes=0;
    unsigned seed_sources(const Seed& seed,uint32_t id){
        unsigned mask=0;
        for(auto ref:seed){
            if(ref.sealed()){
                auto* page=&physical.at(ref.position());
                unsigned slot=find_slot(*page,ref.mask(),id);
                if(slot==UINT32_MAX)continue;
                if(physical.written(ref.position()) && (!role_lru || pin_page(ref.position())))mask|=2;
                if(!(mask&1) && cache(page->owner(),0).contains_prefix(key(page),slot+1))mask|=1;
            }else{
                auto* f=ref.fragment();
                unsigned slot=f->slot(id);
                if(slot!=UINT32_MAX && !(mask&1) && cache(f->owner,0).contains_prefix(key(f),slot+1))mask|=1;
            }
            if(mask==3)break;
        }
        return mask;
    }
    void pack_fragment(Fragment* piece,SeedPagePacker<Fragment*,30>& packer,Seed* seed=nullptr,
                       Trigger cause=Trigger::Drain,bool first=false){
        struct Batch {
            std::vector<Fragment*> pieces;
            unsigned count;
            uint64_t position;
        };
        // A push can close the old page and fill its replacement. Each list
        // lives on the producer until seal has published every fragment.
        static thread_local std::array<Batch,2> batches;
        unsigned ready_count=0;
        {
            std::lock_guard pack_lock(pack_mu);
            auto detach=[&](std::vector<Fragment*>& pieces,unsigned count){
                auto& batch=batches.at(ready_count++);
                batch.pieces.swap(pieces);
                batch.count=count;
                batch.position=allocated.fetch_add(1);
                if(batch.position>(UINT64_MAX>>31))throw std::length_error("page reference exhausted");
                physical.reserve_page(batch.position);
                ++occupancy[count];
                fragments+=batch.pieces.size();
                shared_pages+=batch.pieces.size()>1;
                if(!piece) ++final_pages;
                else if(count==adj_slots) ++full_pages;
                else ++rollover_pages;
            };
            if(piece){
                if(cause==Trigger::Eviction){
                    std::lock_guard lock(seed->mu);
                    auto mask=seed_sources(*seed,piece->owner);
                    ++eviction_hits.attempts[mask];
                    if(first)++eviction_hits.seeds[mask];
                    packer.push(piece,piece->count,detach);
                }else{
                    if(cause==Trigger::Direct)++eviction_hits.direct;
                    else ++drain_pushes;
                    packer.push(piece,piece->count,detach);
                }
            }
            else packer.finish(detach);
        }
        for(unsigned i=0;i<ready_count;++i){
            auto& batch=batches[i];
            seal(batch.pieces,batch.count,batch.position);
            batch.pieces.clear();
        }
    }
    void freeze_seed(Seed& seed,std::vector<Fragment*>& ready_pieces){
        for(auto ref:seed){
            if(ref.sealed())continue;
            auto* piece=ref.fragment();
            if(piece->frozen)continue;
            piece->dirty=materialize(piece,true);
            if(piece->watched){forget(piece);--pending;}
            piece->frozen=true;
            ready_pieces.push_back(piece);
        }
    }
    void pack_frozen(const std::vector<Fragment*>& pieces,Seed* seed,Trigger cause){
        bool first=true;
        for(auto* piece:pieces){
            const unsigned lane=(piece->origin_query%packing_groups)+(piece->internal?packing_groups:0);
            pack_fragment(piece,packers[lane],seed,cause,first);
            first=false;
        }
    }
    bool schedule_dirty(uint64_t token,Trigger cause=Trigger::Eviction){
        auto* seed=find(uint32_t(token>>32));
        if(!seed)throw std::logic_error("unknown seed on eviction");
        std::vector<Fragment*> pieces;
        {
            std::lock_guard lock(seed->mu);
            auto ref=seed->at(uint32_t(token));
            if(ref.sealed() || ref.fragment()->frozen)return false;
            freeze_seed(*seed,pieces);
        }
        pack_frozen(pieces,seed,cause);
        return !pieces.empty();
    }
    void publish(Page* p,const Image& image,int worker){cache(p->owner(),worker).put(key(p),image);}
    void publish(Fragment* p,const Image& image,int worker){cache(p->owner,worker).put(key(p),image);}
    bool publish_dirty(Fragment* p,const Image& image,int worker){
        publish(p,image,worker);
        {
            if(!p->dirty.bytes || p->frozen) throw std::logic_error("invalid seed update");
            const unsigned end=p->dirty.count;
            const bool extending=p->watched!=0;
            bool possible=nodes!=nullptr;
            for(unsigned k=p->watched;possible && k<end;++k) possible=nodes->possible(p->ids[k]);
            if(possible){
                for(;p->watched<end;++p->watched)
                    if(!nodes->watch(p->ids[p->watched],p->token())) break;
                if(p->watched==end){
                    if(validate_recipe){
                        char record[block];
                        for(unsigned k=0;k<end;++k){
                            nodes->copy_watched(p->ids[k],record);
                            const char* original=p->dirty.bytes->data+k*width;
                            uint32_t degree=0;std::memcpy(&degree,original+coordinate_bytes,sizeof(degree));
                            const auto length=coordinate_bytes+sizeof(degree)+uint64_t(degree)*sizeof(uint32_t);
                            if(length>width || std::memcmp(record,original,length)!=0)
                                throw std::logic_error("recipe record differs from original coordinates or edges");
                        }
                        checked_records+=end;
                    }
                    if(extending) ++merged_while_held;
                    else {
                        ++held;
                        auto current=++pending, old=peak.load();
                        while(old<current && !peak.compare_exchange_weak(old,current)) {}
                    }
                    // Prefetch keeps its own normal LRU reference. The pending directory
                    // retains only member IDs and subscriptions, never a second page image.
                    p->dirty.bytes.reset();
                    return true;
                }
            }
            ++missing_trigger;
            if(extending){++missing_extension;--pending;} else ++missing_new;
            forget(p);

        }
        return false;
    }
    void write_loop(void(*pin)()){
        int64_t last_batch_ns=0;
        uint64_t local_writes[2]{};
        pin();io_context_t ctx=0;if(io_setup(64,&ctx)!=0)throw std::runtime_error("path writer io_setup failed");
        for(;;){
            std::vector<Page*> batch;
            unsigned selected[2]{};
            {
                std::unique_lock lock(queue_mu);
                while(batch.empty()){
                    if(queued_count()==0){
                        if(stopping)break;
                        ready.wait(lock);continue;
                    }
                    const auto anchor=rotation_trial::start_ns.load();
                    const auto clock=rotation_trial::now();
                    const auto elapsed=anchor?clock-anchor:0;
                    const auto epoch=elapsed/rotation_trial::epoch_ns;
                    int mode=anchor && files[1]>=0 && !stopping ? rotation_trial::arm(epoch):0;
                    int active=-1;
                    if(mode){
                        const uint64_t slice=rotation_trial::slice_ns(mode);
                        auto offset=elapsed%rotation_trial::epoch_ns;
                        active=(offset/slice+epoch)&1;
                        if(queues[active].empty() || inflight[1-active]){
                            auto delta=std::min(slice-offset%slice,rotation_trial::epoch_ns-offset);
                            ready.wait_until(lock,rotation_trial::Clock::time_point(std::chrono::nanoseconds(clock+delta)));
                            continue;
                        }
                    }
                    while(queued_count() && batch.size()<64){
                        int disk=active;
                        if(disk<0)disk=queues[0].empty()?1:queues[1].empty()?0:
                            static_cast<int>(queues[1].front().sequence < queues[0].front().sequence);
                        auto& q=queues[disk];if(q.empty())break;
                        batch.push_back(q.front().page);q.pop_front();++selected[disk];
                    }
                    for(int i=0;i<2;++i)if(selected[i])++inflight[i];
                    space.notify_all();
                }
                if(batch.empty())break;
            }
            std::vector<Op> ops;
            for(auto* page:batch){
                auto& state=io_state(page);
                std::lock_guard lock(state.mu);
                ops.push_back({page,state.dirty.at(page)});
            }
            {
                std::lock_guard lock(vector_mu);
                for(auto* page:batch){
                    auto job=vector_jobs.find(page->pos);
                    if(job==vector_jobs.end())continue;
                    ops.push_back({nullptr,{vector_pending.at(job->second).bytes,0,-1},job->second});
                    vector_jobs.erase(job);
                }
            }
            residual::writing.fetch_add(1,std::memory_order_relaxed);
            static thread_local uint64_t writer_sample_seq=0;
            bool sample_write=(writer_sample_seq++ & 127)==0;
            int64_t write_start=sample_write?residual::now_ns():0;
            transfer(ctx,ops,true);
            if(sample_write){sampled_write_ns+=residual::now_ns()-write_start;
                             sampled_batch_pages+=ops.size();++sampled_batches;}
            rotation_trial::count_writes(selected[0],selected[1]);
            {
                std::lock_guard lock(queue_mu);
                for(int i=0;i<2;++i)if(selected[i] && --inflight[i]==0)ready.notify_all();
            }
            residual::writing.fetch_sub(1,std::memory_order_relaxed);
            residual::writer_batches.fetch_add(1,std::memory_order_relaxed);
            residual::writer_pages.fetch_add(ops.size(),std::memory_order_relaxed);
            writes+=batch.size();
            for(auto& op:ops){
                if(op.vector_page!=UINT64_MAX){
                    std::lock_guard lock(vector_mu);vector_pending.erase(op.vector_page);++vector_writes;
                    ++local_writes[files[1]>=0 ? ((adj_capacity+op.vector_page)&1) : 0];continue;
                }
                ++local_writes[files[1] >= 0 ? (physical.storage_slot(op.p->pos) & 1) : 0];
                auto& state=io_state(op.p);
                std::lock_guard lock(state.mu);
                physical.mark_written(op.p->pos);
                state.dirty.erase(op.p);
                if(role_lru)state.pending_slots.erase(op.p);
            }
            if(role_lru)role_lru->io_released();
            // Set after the batch is written and the saved slot counts have been published.
            last_batch_ns=residual::now_ns();
        }
        auto prior=last_completion_ns.load(std::memory_order_relaxed);
        while(prior<last_batch_ns && !last_completion_ns.compare_exchange_weak(prior,last_batch_ns,std::memory_order_relaxed)) {}
        for (unsigned disk = 0; disk < 2; ++disk) writes_per_disk[disk] += local_writes[disk];
        io_destroy(ctx);
    }
public:
    void set_node_cache(NeighborCacheNodes* cache,unsigned dimensions){
        nodes=cache; coordinate_bytes=dimensions;
        const char* even=std::getenv("MERIT_GRAPH_EVEN");const char* odd=std::getenv("MERIT_GRAPH_ODD");
        if(even && odd){
            base_vector_fd[0]=open(even,O_RDONLY|O_DIRECT|O_CLOEXEC);
            base_vector_fd[1]=open(odd,O_RDONLY|O_DIRECT|O_CLOEXEC);
            if(base_vector_fd[0]<0 || base_vector_fd[1]<0) throw std::runtime_error("cannot open fallback graph stripes");
        }
        if(!dimensions || dimensions%4 || !adj_capacity || width-dimensions>block-64)
            throw std::invalid_argument("split test requires bounded pages and aligned coordinates");
        adj_slots=std::min(30u,block/(2*dimensions));
        if(adj_slots<slots) throw std::invalid_argument("vector pair cannot fit seed fragment");
        for(unsigned i=0;i<2*packing_groups;++i) packers.emplace_back(adj_slots);
    }
    void node_evicted(const std::vector<uint64_t>& pages){
        for(auto token:pages) if(schedule_dirty(token)) ++node_trigger;
    }
    void drain_at_end(){finish_writes();}
    uint64_t forwarded_count()const{return forwarded.load(std::memory_order_relaxed);}
    size_t waiting_pages() {
        std::lock_guard lock(queue_mu); return queued_count();
    }
    struct Record {uint32_t node,parent,depth;std::vector<char> data;uint64_t own_page=no_page;};
    struct Query {
        std::vector<unsigned char> sources;
        std::vector<Record> records;
        std::unordered_map<uint32_t,size_t> index;
        Record& add_expansion(uint32_t node, uint32_t parent) {
            auto it=index.find(parent);
            if(parent!=UINT32_MAX&&it==index.end())throw std::runtime_error("unobserved path parent");
            unsigned depth=it==index.end()?0:records[it->second].depth+1;
            index.emplace(node,records.size());records.push_back({node,parent,depth,{}});
            return records.back();
        }
        void add_raw(uint32_t node,uint32_t parent,const char* raw,unsigned width) {
            auto& record=add_expansion(node,parent);
            if(record.depth>=3) record.data.assign(raw,raw+width);
        }
        void add(uint32_t node,uint32_t parent,const char* coords,unsigned dim,const uint32_t* nbr,unsigned n,unsigned width){
            if(dim+4+n*4>width)throw std::runtime_error("oversized node record");
            if(add_expansion(node,parent).depth<3 && coords)return;
            auto& data=records.back().data;data.resize(width);
            if(coords) memcpy(data.data(),coords,dim);memcpy(data.data()+dim,&n,4);
            if(n)memcpy(data.data()+dim+4,nbr,n*4);
        }
    };
    struct Location {Page* p=nullptr;uint32_t owner=0,slot=0;Image image;PrefetchQuotaLru::Lease lease;int credited=-1;bool submitted=false;};
    struct Request {uint32_t node;Location location;};
    PathSeedCache(const std::string& file,unsigned rec,unsigned capacity,void(*pin)(),unsigned nodes_per_sector=0)
        :width(rec),slots(rec ? std::min<unsigned>(10,block/rec) : 0),graph_nodes_per_sector(nodes_per_sector){
        if(const char* s=std::getenv("NEIGHBORCACHE_ROLE_DCACHE_PAGES")){
            std::string value(s);
            if(value.empty() || value.find_first_not_of("0123456789")!=std::string::npos)
                throw std::invalid_argument("invalid role D-cache capacity");
            size_t cap=std::stoull(value);
            if(cap){
                adj_capacity=(cap/3)*2;
                vector_capacity=cap-adj_capacity;
                role_lru=std::make_unique<PrefetchQuotaLru>(adj_capacity);
                physical.bounded=true;
            }
        }
        classify_pages=role_lru || std::getenv("NEIGHBORCACHE_ROLE_SPLIT")!=nullptr;
        packers.reserve(2*packing_groups);
        
        {auto warm=std::allocate_shared<Bytes>(std::pmr::polymorphic_allocator<Bytes>{&write_images});}
        write_images.reset_warmup_counts();
        unsigned count=shards;
        if(slots<2 || capacity<count)throw std::runtime_error("invalid path page capacity");
        buffers=std::make_unique<Cache[]>(count);
        for(unsigned i=0;i<count;i++)buffers[i].reserve(capacity/count+(i<capacity%count));
        const char* setting=std::getenv("NEIGHBORCACHE_DCACHE_WRITER_THREADS");
        unsigned count_writers=setting ? std::stoul(setting) : 4;
        if(!count_writers) throw std::invalid_argument("zero path writers");
        if(const char* limit=std::getenv("MERIT_PATH_QUEUE_PAGES")) {
            queue_capacity=std::stoul(limit);
            // Zero selects unbounded producer admission for this experiment.
        }
        std::cout<<"producer_queue_limit="<<queue_capacity<<std::endl;
        writers.reserve(count_writers);
        files[0]=open(file.c_str(),O_CREAT|O_EXCL|O_RDWR|O_DIRECT|O_CLOEXEC,0600);
        if(files[0]<0)throw std::runtime_error("cannot create path cache "+file);
        if (const char* second = std::getenv("MERIT_D_ODD")) {
            files[1] = ::open(second, O_CREAT|O_EXCL|O_RDWR|O_DIRECT|O_CLOEXEC, 0600);
            if (files[1] < 0) { close_files(); throw std::runtime_error("cannot create second D stripe"); }
        }
        try {
            for(unsigned i=0;i<count_writers;++i)
                writers.emplace_back([this,pin]{write_loop(pin);});
        } catch(...) {
            finish_writes(); close_files(); throw;
        }
        std::cout<<"path_writer_count="<<count_writers<<std::endl;
    }
    ~PathSeedCache(){
        finish_writes();
        const auto end_ns=residual::query_end_ns.load();
        std::cout<<"N_writeback held="<<held<<" extended="<<merged_while_held
                 <<" eviction="<<node_trigger<<" missing="<<missing_trigger<<" capacity=0"
                 <<" peak="<<peak<<" limit=0"<<std::endl;
        auto page_pool=write_images.stats();auto node_pool=nodes->record_pool_stats();
        std::cout<<"write_pools pages="<<page_pool.uses<<" page_fallback="<<page_pool.overflow
                 <<" page_peak="<<page_pool.peak<<" page_bytes="<<page_pool.bytes
                 <<" nodes="<<node_pool.uses<<" node_fallback="<<node_pool.overflow
                 <<" node_peak="<<node_pool.peak<<" node_bytes="<<node_pool.bytes<<std::endl;
        std::cout<<"assembly rebuilt="<<rebuilt_for_write<<" reused="<<reused_for_write
                 <<" staged="<<staged_for_write<<" samples="<<sampled_n<<" ns="<<sampled_ns
                 <<" nodes="<<sampled_nodes<<" hist=";
        for(auto& bucket:assembly_hist) std::cout<<bucket.load()<<",";
        std::cout<<std::endl<<"write_batches samples="<<sampled_batches<<" pages="<<sampled_batch_pages
                 <<" ns="<<sampled_write_ns<<std::endl;
        std::cout<<"recipe missing_new="<<missing_new<<" missing_extension="<<missing_extension
                 <<" checked_records="<<checked_records<<std::endl;
        std::cout<<"writeback logical="<<logical_writes<<" final_requests="<<final_requests
                 <<" forwarded_hits="<<forwarded<<std::endl;
        std::cout<<"peak_queued_pages="<<peak_queued<<std::endl;
        if(end_ns) std::cout<<"after_query_drain_ns="<<std::max<int64_t>(0,last_completion_ns.load()-end_ns)<<std::endl;
        // The measured query loop has already finished; audit the drained state.
        std::cout<<"drain_pushes="<<drain_pushes<<std::endl;
        audit_mappings();
        audit_disk_samples();
        close_files();
        std::cout << "D_page_writes_by_disk=" << writes_per_disk[0] << "," << writes_per_disk[1] << std::endl;
        std::cout<<"path cache pages="<<allocated<<" writes="<<writes<<" merge_reads="<<merge_reads
                 <<" cross_worker_hits="<<cross<<" coalesced_worker_reads="<<flights<<std::endl;
    }
private:
    void audit_mappings(){
        const uint64_t checked=allocated.load();
        std::vector<uint32_t> covered(checked,0);
        uint64_t pieces=0;
        for(const auto& bucket:dir)
            for(const auto& entry:bucket.slots)
                for(auto ref:bucket.at(entry.second)){
                    if(!ref.sealed() || ref.position()>=checked)throw std::logic_error("unsealed reference");
                    auto& page=physical.at(ref.position());
                    if(!physical.written(page.pos) || page.pos!=ref.position() || !ref.mask() ||
                       ref.mask()>=(1u<<page.count) || find_slot(page,ref.mask(),entry.first)==UINT32_MAX)
                        throw std::logic_error("invalid compact slot mapping");
                    covered[page.pos]|=ref.mask();
                    ++pieces;
                }
        for(uint64_t i=0;i<checked;++i)
            if(covered[i]!=(1u<<physical.at(i).count)-1)throw std::logic_error("unreferenced disk member");
        for(const auto& state:io_states)
            if(!state.dirty.empty() || !state.flights.empty())throw std::logic_error("unfinished page IO");
        if(classify_pages){
            const auto internal=internal_pages.load();
            std::cout<<"sealed_page_roles leaf="<<checked-internal<<" internal="<<internal<<std::endl;
        }
        uint64_t live_pages=0,live_slots=0,unique=0,sealed_slots=0;
        std::vector<uint64_t> seen;
        for(uint64_t id=0;id<checked;++id){
            auto& page=physical.at(id);sealed_slots+=page.count;
            if(!pin_page(id))continue;
            ++live_pages;live_slots+=page.count;
            for(unsigned k=0;k<page.count;++k){
                size_t word=page.ids[k]/64;auto mask=uint64_t(1)<<(page.ids[k]%64);
                if(word>=seen.size())seen.resize(word+1);
                if(!(seen[word]&mask)){++unique;seen[word]|=mask;}
            }
        }
        uint64_t observed_edges=0,ever_used=0,ever_with_own=0,n_hit=0,n_with=0;
        for(auto& sample:follows)for(auto& kv:sample.admitted){
            ++observed_edges;ever_used+=kv.second.observed!=0;ever_with_own+=kv.second.with_self!=0;
            n_hit+=kv.second.observed;n_with+=kv.second.with_self;
        }
        std::cout<<"dedup_census mode="<<remove_parent<<" parent_served="<<parent_served
                 <<" parent_with_own_disk="<<parent_with_own_disk<<" eligible="<<eligible<<" omitted="<<omitted
                 <<" live_pages="<<live_pages<<" live_slots="<<live_slots<<" live_distinct="<<unique
                 <<" sealed_slots="<<sealed_slots<<" sampled_edges="<<observed_edges<<" sampled_used="<<ever_used
                 <<" sampled_used_with_self="<<ever_with_own<<" sampled_hits="<<n_hit<<" sampled_hits_with_self="<<n_with<<std::endl;
        node_diag::report();
        if(role_lru)role_lru->report();
        if(queued_count() || pieces!=fragments || checked!=allocated.load() || checked!=writes.load() ||
           full_pages+rollover_pages+final_pages!=checked || final_pages>2*packers.size() ||
           std::any_of(packers.begin(),packers.end(),[](const auto& packer){return !packer.empty();}))
            throw std::logic_error("writeback census mismatch");
        uint64_t seed_count=0, seed_slots=0, index_capacity=0;
        for(const auto& bucket:dir){
            seed_count+=bucket.slots.size();
            seed_slots+=bucket.blocks.size()*Directory::block_size;
            index_capacity+=bucket.slots.bucket_count();
        }
        std::cout<<"directory_seeds="<<seed_count<<" seed_slots="<<seed_slots
                 <<" index_capacity="<<index_capacity<<std::endl;
        std::cout<<"compact_ref_bytes="<<sizeof(Ref)<<" disk_record_bytes="<<sizeof(Page)<<" seed_bytes="<<sizeof(Seed)<<" ready_bits_per_page=1"
                 <<" references="<<pieces<<" physical_records="<<checked<<std::endl;
        if(vector_writes.load()!=std::min((checked+1)/2,vector_capacity))throw std::logic_error("vector census");
        std::cout<<"split_directory adjacency_pages="<<checked<<" vector_pages="<<vector_writes
                 <<" slots="<<sealed_slots<<" fallback_vector_requests="<<vector_fallbacks<<" overflow_adjacency_pages="<<(checked>2*vector_capacity?checked-2*vector_capacity:0)<<std::endl;
        std::cout<<"drained_pages_checked="<<checked<<std::endl;
        std::cout<<"packing before_drain="<<before_drain<<" full="<<full_pages<<" rollover="<<rollover_pages<<" tail="<<final_pages
                 <<" multi_fragment="<<shared_pages<<" fragments="<<fragments<<std::endl;
    }
public:
    struct ParentMemo {
        struct Entry { uint32_t id = UINT32_MAX; Seed* seed = nullptr; };
        std::array<Entry,shards> entries{};
    };
    Location lookup(uint32_t node,uint32_t parent,int worker,ParentMemo* memo=nullptr,bool probe=false){
        Location disk;
        for(auto owner:{node,parent}){
            Seed* s;
            if (memo && owner == parent && owner != UINT32_MAX) {
                auto& entry = memo->entries[shard(owner)];
                if (entry.id == owner) s = entry.seed;
                else {
                    s = find(owner);
                    // Directory entries live for the cache lifetime. A miss can change.
                    if (s) entry = {owner, s};
                }
            } else s = find(owner);
            if (!s) continue;
            std::lock_guard lock(s->mu);
            for(auto ref:*s){
                if(!ref.sealed()){
                    auto* f=ref.fragment();
                    unsigned slot=f->slot(node);
                    if(slot==UINT32_MAX)continue;
                    if(probe)return {};
                    auto img=cache(f->owner,worker).get(key(f),slot);
                    if(!img.bytes){img=materialize(f);++forwarded;}
                    if(owner!=node)parent_hit(owner,node,disk.p && disk.owner==node);
                    if(img.worker!=worker)++cross;
                    return {nullptr,owner,slot,img};
                }
                auto* p=&physical.at(ref.position());
                unsigned slot=find_slot(*p,ref.mask(),node);
                if(slot==UINT32_MAX)continue;
                auto& pagecache=cache(p->owner(),worker);
                auto img=probe?pagecache.peek(key(p),slot+1):pagecache.get(key(p),slot);
                if(img.bytes){
                    auto src=img.source.lock();
                    int credited=src ? int(src->role) : -1;
                    if(probe){if(src)role_lru->observe(src,1);return {p,owner,slot,img,{},credited};}
                    if(img.worker!=worker)++cross;
                    if(owner!=node)parent_hit(owner,node,disk.p && disk.owner==node);
                    if(role_lru)role_lru->hit(src,true,img.worker>=0,owner!=node);
                    return {p,owner,slot,img,{},credited};
                }
                if(!physical.written(p->pos)){
                    auto& state=io_state(p);
                    std::lock_guard io_lock(state.mu);
                    auto it=state.dirty.find(p);
                    if(it!=state.dirty.end()){if(probe)return {}; if(owner!=node)parent_hit(owner,node,disk.p && disk.owner==node); ++forwarded;return {p,owner,slot,it->second};}
                }
                if(!disk.p){
                    auto lease=role_lru ? pin_page(p->pos) : PrefetchQuotaLru::Lease{};
                    if(role_lru && !lease)continue;
                    disk={p,owner,slot,{},std::move(lease)};
                }
                break;
            }
        }
        if(probe)return {};
        if(disk.lease){role_lru->hit(disk.lease,false);disk.image.source=disk.lease;}
        return disk;
    }
    const char* record(const Location& l)const{
        if(l.p)throw std::logic_error("sealed adjacency is not a full record");
        return l.image.bytes->data+width*l.slot;
    }
    const uint32_t* list(const Location& l) const {
        unsigned off=reinterpret_cast<const uint16_t*>(l.image.bytes->data)[l.slot];
        if(off<64 || off>block-4 || off%4)throw std::logic_error("corrupt split offset");
        auto ptr=reinterpret_cast<const uint32_t*>(l.image.bytes->data+off);
        if(*ptr>(block-off-4)/4)throw std::logic_error("corrupt split list");
        return ptr;
    }
    struct VectorAddress {int fd; uint64_t offset; unsigned slot_offset;};
    bool vector_address(uint64_t pos,unsigned slot,char* dest,VectorAddress& a){
        auto pair=pos/2;
        unsigned byte=((pos%2)*adj_slots+slot)*coordinate_bytes;
        if(pair>=vector_capacity){
            if(!graph_nodes_per_sector || base_vector_fd[0]<0)throw std::runtime_error("split overflow needs striped graph");
            auto node=physical.at(pos).ids[slot];
            uint64_t sector=1+node/graph_nodes_per_sector;
            a={base_vector_fd[sector%2],(sector/2)*block,(node%graph_nodes_per_sector)*width};
            ++vector_fallbacks;return true;
        }
        {
            std::lock_guard lock(vector_mu);
            auto it=vector_pending.find(pair);
            if(it!=vector_pending.end()){
                if(dest)memcpy(dest,it->second.bytes->data+byte,coordinate_bytes);
                return false;
            }
        }
        auto addr=adj_capacity+pair;
        a={page_file(addr),page_offset(addr),byte};
        return true;
    }
    // Host I/O tickets carry an immutable slot prefix. A later append cannot
    // make a slot outside that prefix safe to consume from an older read.
    void prepare_external(Location& loc,int worker,int& fd,uint64_t& offset) {
        loc.image={std::make_shared<Bytes>(),unsigned(loc.p->count),worker,loc.image.source};
        fd=page_file(physical.storage_slot(loc.p->pos));
        offset=page_offset(physical.storage_slot(loc.p->pos));
    }
    bool share_external(const Location& primary,Location& other) {
        if(primary.p!=other.p || other.slot>=primary.image.count) return false;
        other.image=primary.image;
        return true;
    }
    void publish_external(const Location& loc,int worker) {
        publish(loc.p,loc.image,worker);
    }
    uint64_t page_count() const { return allocated.load(); }
    uint64_t write_count() const { return writes.load()+vector_writes.load(); }
    unsigned fetch(std::vector<Request>& req,int worker,io_context_t ctx, AlignedFileReader& reader, std::vector<FdAlignedRead>& combined,
                   const std::function<void()>& while_reading={}, const std::function<void()>& while_pending={}){
        struct Load {std::shared_ptr<std::promise<Image>> promise;std::shared_future<Image> future;Image image;uint32_t owner;};
        std::unordered_map<Page*,Load> loads;std::vector<Op> ops;
        for(auto& r:req){
            auto& loc=r.location;auto p=loc.p;if(loads.count(p))continue;
            auto& state=io_state(p);
            std::lock_guard lock(state.mu);
            Load job{};job.owner=p->owner();
            job.image=cache(p->owner(),worker).get(key(p),p->count-1);
            if(!job.image.bytes){
                auto it=state.flights.find(p);
                if(it!=state.flights.end()){job.future=it->second;++flights;}
                else {
                    job.promise=std::make_shared<std::promise<Image>>();job.future=job.promise->get_future().share();
                    state.flights.emplace(p,job.future);
                    job.image={std::make_shared<Bytes>(),unsigned(p->count),worker,loc.image.source};
                    ops.push_back({p,job.image});
                    if(loc.lease)role_lru->observe(loc.lease,0);
                }
            }
            loads.emplace(p,std::move(job));
        }
        for (const auto& op : ops)
        {
            combined.emplace_back(page_file(physical.storage_slot(op.p->pos)), page_offset(physical.storage_slot(op.p->pos)), block, op.image.bytes->data);
            auto& r = combined.back();
            r.member_ids = op.p->ids.data();
            r.members = 0;
            r.record_width = width;
            r.nodes_per_sector = graph_nodes_per_sector;
        }
        try {
            if (!combined.empty()) reader.read_multi_with_work(combined,ctx,while_reading,while_pending);
        } catch (...) {
            auto error = std::current_exception();
            for (auto& entry : loads) {
                auto& job = entry.second;
                if (!job.promise) continue;
                auto& state=io_state(entry.first);
                std::lock_guard lock(state.mu);
                state.flights.erase(entry.first);
                job.promise->set_exception(error);
            }
            throw;
        }
        for(auto& it:loads){
            auto& j=it.second;if(!j.promise)continue;
            publish(it.first,j.image,worker);
            {auto& state=io_state(it.first);std::lock_guard lock(state.mu);state.flights.erase(it.first);}
            j.promise->set_value(j.image);
        }
        for(auto& r:req){
            auto& j=loads.at(r.location.p);
            r.location.submitted=bool(j.promise);
            if(j.image.bytes) r.location.image=j.image;
            else { residual::Scope joining(residual::InflightJoin); r.location.image=j.future.get(); }
            if(r.location.slot>=r.location.image.count){
                throw std::logic_error("slot outside immutable physical page");
            }
        }
        // Each request now owns an independent memory image. Drop every disk
        // pin before the caller admits nodes and can trigger another D write.
        for(auto& r:req)r.location.lease.reset();
        if(role_lru)role_lru->io_released();
        return ops.size();
    }
private:
    using Group=std::vector<const Record*>;
    static unsigned find_slot(const Page& page,unsigned mask,uint32_t node){
        while(mask){
            unsigned slot=__builtin_ctz(mask);
            if(page.ids[slot]==node)return slot;
            mask&=mask-1;
        }
        return UINT32_MAX;
    }
    bool missing_member(const Seed& seed,uint32_t node){
        for(auto ref:seed){
            unsigned slot=ref.sealed()?find_slot(physical.at(ref.position()),ref.mask(),node)
                                      :ref.fragment()->slot(node);
            if(slot==UINT32_MAX)continue;
            if(!role_lru || !ref.sealed())return false;
            auto* p=&physical.at(ref.position());
            if(pin_page(p->pos) || cache(p->owner(),0).contains_prefix(key(p),slot+1))return false;
        }
        return true;
    }
    void append(Query& q,uint32_t seed,const Group& group,Seed& s,int worker,uint64_t origin_query,bool internal,
                std::vector<Fragment*>& ready_pieces){
        bool trigger=false;
        residual::Scope meta(residual::SeedMetadata);
        Group missing;
        for(auto r:group){
            if(!missing_member(s,r->node))continue;
            if(r!=group.front() && r->own_page!=no_page){
                const auto key=edge(seed,r->node), hash=mix(key);
                if(!benefited(hash) && pin_page(r->own_page)){
                    candidate(key,hash);
                    if(remove_parent){omitted.fetch_add(1,std::memory_order_relaxed);continue;}
                }
            }
            missing.push_back(r);
        }
        meta.stop();
        size_t i=0;
        while(i<missing.size()) {
            Fragment* p=nullptr;
            if(s.length && !s.at(s.length-1).sealed())p=s.at(s.length-1).fragment();
            if(!p || p->frozen || p->count==slots){
                auto fresh=std::make_unique<Fragment>();
                fresh->owner=seed;fresh->index=uint32_t(s.length);fresh->origin_query=origin_query;
                s.append_ref(fresh.get());
                p=fresh.release();
            }
            if(internal)p->internal=true;
            Image img;
            {
                unsigned old=p->count;
                if(old==slots) continue;
                unsigned n=old;
                if(!old) p->ids[n++]=seed;
                auto begin=i;
                while(i<missing.size() && n<slots) {
                    const auto* child=missing[i++];
                    if(std::find(p->ids.begin(),p->ids.begin()+n,child->node)==p->ids.begin()+n){
                        p->ids[n++]=child->node;
                    }
                }
                if(n==old) continue;
                img={std::make_shared<Bytes>(),n,worker};
                if(!old)
                    memcpy(img.bytes->data,q.records[q.index.at(seed)].data.data(),width);
                else {
                    auto prefix=p->dirty.bytes?p->dirty:cache(p->owner,worker).get(key(p),old-1);
                    if(prefix.bytes) memcpy(img.bytes->data,prefix.bytes->data,old*width);
                    else if(p->watched==old) copy_members(p,img.bytes->data);
                    else throw std::logic_error("unavailable mutable seed prefix");
                }
                unsigned slot=old?old:1;
                for(size_t j=begin;j<i && slot<n;++j) {
                    if(missing[j]->node!=p->ids[slot]) continue;
                    memcpy(img.bytes->data+width*slot++,missing[j]->data.data(),width);
                }
                if(slot!=n) std::terminate();
                for(unsigned k=old;k<n;++k){
                    uint32_t degree;
                    memcpy(&degree,img.bytes->data+k*width+coordinate_bytes,4);
                    p->list_bytes[k]=4+4*degree;
                }
                p->dirty=img;
                p->count=n;
                ++logical_writes;
            }
            if(!publish_dirty(p,img,worker)) trigger=true;
        }
        if(trigger) freeze_seed(s,ready_pieces);
    }
public:
    void commit(Query& q,int worker,io_context_t ctx=nullptr) {
        // New fragments from one query use the same open page when eviction triggers them.
        const uint64_t origin_query=next_query_group.fetch_add(1,std::memory_order_relaxed);
        std::unordered_map<uint32_t,Group> groups;
        for(auto& r:q.records) if(r.depth>=4) groups[r.parent].push_back(&r);
        std::vector<uint32_t> order;
        for(auto& r:q.records) if(groups.count(r.node))order.push_back(r.node);
        static const bool create_only = std::getenv("MERIT_SEED_CREATE_ONLY") != nullptr;
        size_t internal_seeds=0;
        for(auto id:order){
            auto* seed=find(id,true);
            const auto& children=groups.at(id);
            // Classify the whole seed from all children expanded in this query,
            // including children already cached. Only missing records are appended.
            const bool internal=std::any_of(children.begin(),children.end(),[&](const Record* child){
                return groups.count(child->node)!=0;
            });
            internal_seeds+=internal;
            std::vector<Fragment*> pieces;
            {
                std::lock_guard lock(seed->mu);
                if(create_only && seed->length)continue;
                append(q,id,children,*seed,worker,origin_query,internal,pieces);
            }
            pack_frozen(pieces,seed,Trigger::Direct);
        }
        if(role_lru)role_lru->query_finished(order.size()-internal_seeds,internal_seeds);
    }
};
}
