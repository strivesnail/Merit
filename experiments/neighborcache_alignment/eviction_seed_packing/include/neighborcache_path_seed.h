#pragma once
#include "neighborcache_nodes.h"
#include "seed_page_packer.h"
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
    struct Image { std::shared_ptr<Bytes> bytes; unsigned count=0; int worker=-1; };
    // Disk pages are immutable. Dirty images and in-flight futures live only
    // in the cache shard while a write or read is outstanding.
    struct Page {
        uint64_t pos : 56;
        uint64_t count : 8;
        std::array<uint32_t,10> ids;
        uint32_t owner() const { return ids[0]; }
    };
    // Chunks never move. A chunk and its address are installed under pack_mu
    // before any seed publishes a reference into it.
    class PhysicalDirectory {
        static constexpr unsigned chunk_bits=12;
        struct Chunk {
            std::array<Page,4096> pages;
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
            levels[l][block-first]=std::make_unique<Chunk>();
        }
    } physical;
    struct Fragment {
        uint32_t owner,index;
        uint16_t packing_group;
        bool frozen=false;
        uint8_t watched=0,count=0;
        Image dirty;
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
        Ref(uint64_t pos,unsigned mask):bits((pos<<11)|(uint64_t(mask)<<1)|1){}
        bool sealed() const {return (bits&1)!=0;}
        Fragment* fragment() const {return reinterpret_cast<Fragment*>(uintptr_t(bits));}
        uint64_t position() const {return bits>>11;}
        unsigned mask() const {return (bits>>1)&1023;}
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
    static_assert(sizeof(Seed)==16 && sizeof(Page)==48);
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
        std::unordered_map<Page*,std::shared_future<Image>> flights;
    };
    std::array<IOState,shards> io_states;
    IOState& io_state(Page* page){return io_states[page->pos%shards];}
    WritebackPool write_images{2048};
    Directory dir[shards];
    std::unique_ptr<Cache[]> buffers;
    unsigned width, slots, graph_nodes_per_sector;

    std::vector<SeedPagePacker<Fragment*,10>> packers;
    std::atomic<uint64_t> next_query_group{0};
    std::mutex pack_mu;
    uint64_t full_pages=0,rollover_pages=0,final_pages=0,fragments=0,shared_pages=0,before_drain=0;
    std::array<uint64_t,11> occupancy{};
    std::array<int, 2> files{-1, -1};
    std::array<std::atomic<uint64_t>, 2> writes_per_disk{};
    int page_file(uint64_t page) const {
        return files[files[1] >= 0 ? (page & 1) : 0];
    }
    uint64_t page_offset(uint64_t page) const {
        return (files[1] >= 0 ? page >> 1 : page) * block;
    }
    void close_files() {
        for (int file : files) if (file >= 0) ::close(file);
    }
    std::atomic<uint64_t> allocated{0},writes{0},merge_reads{0},cross{0},flights{0};
    std::mutex queue_mu; std::condition_variable ready,space;
    struct Ticket {uint64_t sequence;Page* page;};
    std::array<std::deque<Ticket>,2> queues;
    uint64_t sequence=0;
    unsigned inflight[2]{};
    size_t queued_count() const {return queues[0].size()+queues[1].size();}
    int stripe(Page* p) const {return files[1]>=0 ? p->pos&1 : 0;}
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
    struct Op {Page* p;Image image;};
    void transfer(io_context_t ctx,std::vector<Op>& ops,bool writing){
        for(size_t off=0;off<ops.size();off+=64){
            const size_t n=std::min<size_t>(64,ops.size()-off);
            struct iocb cb[64]; struct iocb* ptr[64]; struct io_event events[64];
            for(size_t i=0;i<n;++i){
                auto& o=ops[off+i];auto offset=page_offset(o.p->pos); const int fd=page_file(o.p->pos);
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
        for(const auto& sample:verify_on_disk){
            ssize_t bytes;
            do {bytes=::pread(page_file(sample.first),observed.data,block,page_offset(sample.first));}
            while(bytes<0 && errno==EINTR);
            if(bytes!=block || std::memcmp(observed.data,sample.second->data,block))
                throw std::logic_error("packed disk contents differ from sealed image");
        }
        std::cout<<"verified_disk_samples="<<verify_on_disk.size()<<std::endl;
    }
    void seal(const std::vector<Fragment*>& pieces,unsigned count,uint64_t position){
        if(pieces.empty() || !count || count>slots) throw std::logic_error("invalid sealed page");
        auto* disk=&physical.at(position);
        auto bytes=std::allocate_shared<Bytes>(std::pmr::polymorphic_allocator<Bytes>{&write_images});
        unsigned occupied=0;
        // Frozen fragments have a single packer owner. Lookup can still read
        // their immutable image under the seed lock until its reference switches.
        for(auto* piece:pieces){
            if(!piece->frozen || !piece->dirty.bytes)throw std::logic_error("invalid frozen seed");
            for(unsigned k=0;k<piece->count;++k){
                auto end=disk->ids.begin()+occupied;
                if(std::find(disk->ids.begin(),end,piece->ids[k])!=end)continue;
                if(occupied==count)throw std::logic_error("seed exceeds remaining space");
                disk->ids[occupied]=piece->ids[k];
                std::memcpy(bytes->data+width*occupied++,piece->dirty.bytes->data+width*k,width);
            }
        }
        if(occupied!=count) throw std::logic_error("packed slot count mismatch");
        disk->pos=position;
        disk->count=count;
        if(validate_recipe && (position%1024<2)){
            std::lock_guard lock(verify_mu);
            verify_on_disk.emplace_back(position,bytes);
        }
        Image img{bytes,count,-1};
        auto& state=io_state(disk);
        {std::lock_guard lock(state.mu);state.dirty.emplace(disk,img);}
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
                if(physical.written(ref.position()))mask|=2;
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
    void pack_fragment(Fragment* piece,SeedPagePacker<Fragment*,10>& packer,Seed* seed=nullptr,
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
                if(batch.position>(UINT64_MAX>>11))throw std::length_error("page reference exhausted");
                physical.reserve_page(batch.position);
                ++occupancy[count];
                fragments+=batch.pieces.size();
                shared_pages+=batch.pieces.size()>1;
                if(!piece) ++final_pages;
                else if(count==slots) ++full_pages;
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
            pack_fragment(piece,packers[piece->packing_group],seed,cause,first);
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
            writes+=ops.size();
            for(auto& op:ops){
                ++local_writes[files[1] >= 0 ? (op.p->pos & 1) : 0];
                auto& state=io_state(op.p);
                std::lock_guard lock(state.mu);
                physical.mark_written(op.p->pos);
                state.dirty.erase(op.p);
            }
            // Set after the batch is written and the saved slot counts have been published.
            last_batch_ns=residual::now_ns();
        }
        auto prior=last_completion_ns.load(std::memory_order_relaxed);
        while(prior<last_batch_ns && !last_completion_ns.compare_exchange_weak(prior,last_batch_ns,std::memory_order_relaxed)) {}
        for (unsigned disk = 0; disk < 2; ++disk) writes_per_disk[disk] += local_writes[disk];
        io_destroy(ctx);
    }
public:
    void set_node_cache(NeighborCacheNodes* cache,unsigned dimensions){nodes=cache;coordinate_bytes=dimensions;}
    void node_evicted(const std::vector<uint64_t>& pages){
        for(auto token:pages) if(schedule_dirty(token)) ++node_trigger;
    }
    void drain_at_end(){finish_writes();}
    uint64_t forwarded_count()const{return forwarded.load(std::memory_order_relaxed);}
    size_t waiting_pages() {
        std::lock_guard lock(queue_mu); return queued_count();
    }
    struct Record {uint32_t node,parent,depth;std::vector<char> data;};
    struct Query {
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
            if(add_expansion(node,parent).depth<3)return;
            auto& data=records.back().data;data.resize(width);
            memcpy(data.data(),coords,dim);memcpy(data.data()+dim,&n,4);
            if(n)memcpy(data.data()+dim+4,nbr,n*4);
        }
    };
    struct Location {Page* p=nullptr;uint32_t owner=0,slot=0;Image image;};
    struct Request {uint32_t node;Location location;};
    PathSeedCache(const std::string& file,unsigned rec,unsigned capacity,void(*pin)(),unsigned nodes_per_sector=0)
        :width(rec),slots(rec ? std::min<unsigned>(10,block/rec) : 0),graph_nodes_per_sector(nodes_per_sector){
        packers.reserve(packing_groups);
        for(unsigned i=0;i<packing_groups;++i) packers.emplace_back(slots);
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
        std::vector<uint16_t> covered(checked,0);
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
        if(queued_count() || pieces!=fragments || checked!=allocated.load() || checked!=writes.load() ||
           full_pages+rollover_pages+final_pages!=checked || final_pages>packers.size() ||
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
        std::cout<<"drained_pages_checked="<<checked<<std::endl;
        std::cout<<"packing before_drain="<<before_drain<<" full="<<full_pages<<" rollover="<<rollover_pages<<" tail="<<final_pages
                 <<" multi_fragment="<<shared_pages<<" fragments="<<fragments<<std::endl;
    }
public:
    struct ParentMemo {
        struct Entry { uint32_t id = UINT32_MAX; Seed* seed = nullptr; };
        std::array<Entry,shards> entries{};
    };
    Location lookup(uint32_t node,uint32_t parent,int worker,ParentMemo* memo=nullptr){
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
                    auto img=cache(f->owner,worker).get(key(f),slot);
                    if(!img.bytes){img=materialize(f);++forwarded;}
                    if(img.worker!=worker)++cross;
                    return {nullptr,owner,slot,img};
                }
                auto* p=&physical.at(ref.position());
                unsigned slot=find_slot(*p,ref.mask(),node);
                if(slot==UINT32_MAX)continue;
                auto img=cache(p->owner(),worker).get(key(p),slot);
                if(img.bytes){if(img.worker!=worker)++cross;return {p,owner,slot,img};}
                if(!physical.written(p->pos)){
                    auto& state=io_state(p);
                    std::lock_guard io_lock(state.mu);
                    auto it=state.dirty.find(p);
                    if(it!=state.dirty.end()){++forwarded;return {p,owner,slot,it->second};}
                }
                if(!disk.p)disk={p,owner,slot,{}};
                break;
            }
        }
        return disk;
    }
    const char* record(const Location& l)const{return l.image.bytes->data+width*l.slot;}
    // Host I/O tickets carry an immutable slot prefix. A later append cannot
    // make a slot outside that prefix safe to consume from an older read.
    void prepare_external(Location& loc,int worker,int& fd,uint64_t& offset) {
        loc.image={std::make_shared<Bytes>(),unsigned(loc.p->count),worker};
        fd=page_file(loc.p->pos);
        offset=page_offset(loc.p->pos);
    }
    bool share_external(const Location& primary,Location& other) {
        if(primary.p!=other.p || other.slot>=primary.image.count) return false;
        other.image=primary.image;
        return true;
    }
    void publish_external(const Location& loc,int worker) {
        publish(loc.p,loc.image,worker);
    }
    const char *finish_external(Location &loc) {
        if (loc.slot >= loc.image.count)
            throw std::logic_error("slot outside completed page");
        return record(loc);
    }
    uint64_t page_count() const { return allocated.load(); }
    uint64_t write_count() const { return writes.load(); }
    unsigned fetch(std::vector<Request>& req,int worker,io_context_t ctx, AlignedFileReader& reader, std::vector<FdAlignedRead>& combined,
                   const std::function<void()>& while_reading={}){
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
                    job.image={std::make_shared<Bytes>(),unsigned(p->count),worker};
                    ops.push_back({p,job.image});
                }
            }
            loads.emplace(p,std::move(job));
        }
        for (const auto& op : ops)
        {
            combined.emplace_back(page_file(op.p->pos), page_offset(op.p->pos), block, op.image.bytes->data);
            auto& r = combined.back();
            r.member_ids = op.p->ids.data();
            r.members = op.image.count;
            r.record_width = width;
            r.nodes_per_sector = graph_nodes_per_sector;
        }
        try {
            if (!combined.empty()) reader.read_multi_with_work(combined,ctx,while_reading);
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
            if(j.image.bytes) r.location.image=j.image;
            else { residual::Scope joining(residual::InflightJoin); r.location.image=j.future.get(); }
            if(r.location.slot>=r.location.image.count){
                throw std::logic_error("slot outside immutable physical page");
            }
        }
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
    bool missing_member(const Seed& seed,uint32_t node)const{
        for(auto ref:seed){
            unsigned slot=ref.sealed()?find_slot(physical.at(ref.position()),ref.mask(),node)
                                      :ref.fragment()->slot(node);
            if(slot!=UINT32_MAX)return false;
        }
        return true;
    }
    void append(Query& q,uint32_t seed,const Group& group,Seed& s,int worker,uint16_t packing_group,
                std::vector<Fragment*>& ready_pieces){
        bool trigger=false;
        residual::Scope meta(residual::SeedMetadata);
        Group missing;
        for(auto r:group)
            if(missing_member(s,r->node))
                missing.push_back(r);
        meta.stop();
        size_t i=0;
        while(i<missing.size()) {
            Fragment* p=nullptr;
            if(s.length && !s.at(s.length-1).sealed())p=s.at(s.length-1).fragment();
            if(!p || p->frozen || p->count==slots){
                auto fresh=std::make_unique<Fragment>();
                fresh->owner=seed;fresh->index=uint32_t(s.length);fresh->packing_group=packing_group;
                s.append_ref(fresh.get());
                p=fresh.release();
            }
            Image img;
            {
                unsigned old=p->count;
                if(old==slots) continue;
                unsigned n=old;
                if(!old) p->ids[n++]=seed;
                auto begin=i;
                while(i<missing.size() && n<slots) {
                    auto node=missing[i++]->node;
                    if(std::find(p->ids.begin(),p->ids.begin()+n,node)==p->ids.begin()+n)
                        p->ids[n++]=node;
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
        const uint16_t packing_group=next_query_group.fetch_add(1,std::memory_order_relaxed)%packing_groups;
        std::unordered_map<uint32_t,Group> groups;
        for(auto& r:q.records) if(r.depth>=4) groups[r.parent].push_back(&r);
        std::vector<uint32_t> order;
        for(auto& r:q.records) if(groups.count(r.node)) order.push_back(r.node);
        static const bool create_only = std::getenv("MERIT_SEED_CREATE_ONLY") != nullptr;
        for(auto id:order){
            auto* seed=find(id,true);
            std::vector<Fragment*> pieces;
            {
                std::lock_guard lock(seed->mu);
                if(create_only && seed->length)continue;
                append(q,id,groups.at(id),*seed,worker,packing_group,pieces);
            }
            pack_frozen(pieces,seed,Trigger::Direct);
        }
    }
};
}
