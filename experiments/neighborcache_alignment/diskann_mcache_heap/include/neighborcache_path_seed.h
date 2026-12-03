#pragma once
#include "neighborcache_nodes.h"
#include "seed_heat_heap.h"
#include "neighborcache_metadata_cache.h"
#include <unordered_set>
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


class PathSeedCache {
    static constexpr unsigned block=4096, shards=64;
    struct alignas(block) Bytes { char data[block]{}; };
    struct Image { std::shared_ptr<Bytes> bytes; unsigned count=0; int worker=-1; };

    struct Page {
        uint64_t pos = 0, generation = 0, checksum = 0;
        unsigned count = 0;
        std::array<uint32_t, 10> ids{};
        std::atomic<bool> written{false};
        uint32_t owner() const { return ids[0]; }
    };
    struct Key {
        uint64_t id;
        bool physical;
        bool operator==(Key b)const{return id==b.id && physical==b.physical;}
    };
    struct Hash { size_t operator()(Key k) const {return std::hash<uint64_t>{}(k.id)^(size_t(k.physical)<<23);} };
    static Key key(Page* p){return {p->generation,true};}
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
    std::unique_ptr<Cache[]> buffers;
    unsigned width, slots, graph_nodes_per_sector;
    NeighborCacheNodes *nodes = nullptr;
    NeighborCacheMetadataCache metadata;
    using Rank = std::pair<uint16_t, uint32_t>;
    SeedHeatHeap<std::less<Rank>> candidates;
    SeedHeatHeap<std::greater<Rank>> victims;
    // policy_mu protects heat and heap transitions. Only directory publication
    // takes directory_mu exclusively. Readers pin the generation under this lock.
    std::mutex policy_mu, assembly_mu;
    std::shared_mutex directory_mu;
    std::unordered_map<uint32_t, std::shared_ptr<Page>> resident;
    uint64_t capacity_pages = 0, generation = 0;
    uint64_t inserts = 0, replacements = 0, refreshes = 0, busy = 0;
    std::atomic<uint64_t> fill_reads{0}, sampled_batches{0}, sampled_batch_pages{0}, sampled_write_ns{0};
    bool audit = std::getenv("MERIT_CHECK_NCACHE_RECIPES") != nullptr;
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
    std::atomic<uint64_t> allocated{0},writes{0},cross{0},flights{0};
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
    std::atomic<uint64_t> forwarded{0};
    void finish_writes() {
        if (draining.exchange(true)) return;
        { std::lock_guard lock(queue_mu); stopping = true; }
        ready.notify_all();
        for (auto &writer : writers) writer.join();
    }
    static unsigned shard(uint32_t n){n^=n>>16;n*=0x7feb352du;n^=n>>15;return n&(shards-1);}
    Cache& cache(uint32_t owner,int worker){return buffers[shard(owner)];}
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
    void publish(Page* p,const Image& image,int worker){cache(p->owner(),worker).put(key(p),image);}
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
                state.dirty.erase(op.p);
                op.p->written.store(true, std::memory_order_release);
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
    void set_node_cache(NeighborCacheNodes* cache, unsigned) { nodes = cache; }
    void drain_at_end(){finish_writes(); if (audit) verify_disk();}
    uint64_t forwarded_count()const{return forwarded.load(std::memory_order_relaxed);}
    size_t waiting_pages() {
        std::lock_guard lock(queue_mu); return queued_count();
    }
    struct Record {
        uint32_t node, parent;
        std::vector<char> data;
    };
    struct Query {
        std::vector<Record> records;
        std::unordered_map<uint32_t, size_t> index;
        void add(uint32_t node, uint32_t parent, const char* coords, unsigned dim,
                 const uint32_t* neighbors, unsigned count, unsigned width) {
            if (dim + sizeof(count) + sizeof(uint32_t) * count > width)
                throw std::runtime_error("oversized node record");
            index.emplace(node, records.size());
            records.push_back({node, parent, std::vector<char>(width)});
            auto &data = records.back().data;
            std::memcpy(data.data(), coords, dim);
            std::memcpy(data.data() + dim, &count, sizeof(count));
            if (count) std::memcpy(data.data() + dim + sizeof(count), neighbors, count * sizeof(uint32_t));
        }
    };
    struct Location {
        Page* p = nullptr;
        uint32_t owner = 0, slot = 0;
        Image image;
        std::shared_ptr<Page> lease;
    };
    struct Request {uint32_t node;Location location;};
    PathSeedCache(const std::string& file,unsigned rec,unsigned capacity,void(*pin)(),unsigned nodes_per_sector=0)
        :width(rec),slots(rec ? std::min<unsigned>(10,block/rec) : 0),graph_nodes_per_sector(nodes_per_sector){

        const auto configured = [](const char* name, uint64_t fallback, uint64_t maximum) {
            const char* value = std::getenv(name);
            if (!value) return fallback;
            size_t consumed = 0;
            uint64_t result = std::stoull(value, &consumed);
            if (!result || consumed != std::strlen(value) || result > maximum)
                throw std::invalid_argument(name);
            return result;
        };
        capacity_pages = configured("NEIGHBORCACHE_DCACHE_CAP", 65536, UINT32_MAX / 2);
        auto mcap = configured("NEIGHBORCACHE_MCACHE_CAP", capacity_pages * 2, UINT32_MAX - 64);
        auto threshold = configured("NEIGHBORCACHE_SEED_T", 2, UINT8_MAX);
        if (mcap <= capacity_pages) throw std::invalid_argument("M-cache must have room for candidates");
        metadata.init(mcap, threshold);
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

        std::cout << "heat_policy d_pages=" << capacity_pages << " m_records=" << mcap
                  << " edge_threshold=" << threshold << " heap_shards=4" << std::endl;
    }
    ~PathSeedCache() {
        finish_writes();
        close_files();
        std::cout << "heap_cache pages=" << allocated << " inserts=" << inserts
                  << " replacements=" << replacements << " refreshes=" << refreshes
                  << " busy=" << busy << " writes=" << writes << " fill_base_reads=" << fill_reads
                  << " cross_worker_hits=" << cross << " coalesced_reads=" << flights << std::endl;
        std::cout << "D_page_writes_by_disk=" << writes_per_disk[0] << "," << writes_per_disk[1] << std::endl;
    }
    Location lookup(uint32_t node, uint32_t parent, int worker) {
        Location disk;
        for (auto owner : {node, parent}) {
            std::shared_ptr<Page> page;
            {
                std::shared_lock lock(directory_mu);
                auto it = resident.find(owner);
                if (it == resident.end()) continue;
                page = it->second;
            }
            auto end = page->ids.begin() + page->count;
            auto it = std::find(page->ids.begin(), end, node);
            if (it == end) continue;
            auto slot = static_cast<unsigned>(it - page->ids.begin());
            auto image = cache(owner, worker).get(key(page.get()), slot);
            if (image.bytes) {
                if (image.worker != worker) ++cross;
                return {page.get(), owner, slot, image, page};
            }
            if (!page->written.load(std::memory_order_acquire)) {
                auto &state = io_state(page.get());
                std::lock_guard lock(state.mu);
                auto pending = state.dirty.find(page.get());
                if (pending != state.dirty.end()) {
                    ++forwarded;
                    return {page.get(), owner, slot, pending->second, page};
                }
            }
            if (!disk.p) disk = {page.get(), owner, slot, {}, page};
            if (node == parent) break;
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
    using Metadata = NeighborCacheMetadataCache;
    void index_seed(uint32_t id) {
        Metadata::Snapshot snapshot;
        if (!metadata.snapshot(id, snapshot)) return;
        if (resident.count(id))
            victims.put(snapshot.slot_id, snapshot.score);
        else if (snapshot.score && !snapshot.significant.empty() && nodes->contains(id))
            candidates.put(snapshot.slot_id, snapshot.score);
        else
            candidates.erase(snapshot.slot_id);
    }

    void decay() {
        metadata.halve_heat();
        for (uint64_t slot = 0; slot < metadata.slot_capacity(); ++slot) {
            uint32_t id = metadata.node_at(slot);
            if (id != Metadata::kInvalid) index_seed(id);
        }
    }

    void observe(const Query &query) {
        std::unordered_set<uint32_t> touched;
        const auto track = [&](const Metadata::TouchResult &event) {
            if (event.evicted_slot != Metadata::kInvalid) candidates.erase(event.evicted_slot);
            if (event.present) touched.insert(event.node_id);
        };
        for (const auto &record : query.records) {
            auto event = metadata.on_expand(record.node);
            if (event.heat_update_deferred) {
                decay();
                event = metadata.on_expand(record.node);
            }
            track(event);
            if (record.parent != Metadata::kInvalid)
                track(metadata.on_edge(record.parent, record.node));
        }
        if (metadata.heat_decay_pending()) decay();
        for (auto id : touched) index_seed(id);
    }

    struct Plan {
        uint32_t seed = Metadata::kInvalid, victim = Metadata::kInvalid;
        std::array<uint32_t, 10> ids{};
        unsigned count = 0;
    };

    Plan members(uint32_t seed, uint32_t victim) {
        Metadata::Snapshot snapshot;
        Plan plan;
        if (!metadata.snapshot(seed, snapshot) || snapshot.significant.empty()) return plan;
        plan.seed = seed;
        plan.victim = victim;
        plan.ids[plan.count++] = seed;
        for (auto edge : snapshot.significant) {
            if (plan.count == slots) break;
            if (edge.first != seed) plan.ids[plan.count++] = edge.first;
        }
        // Compare membership independently of changes in the relative heat of selected children.
        std::sort(plan.ids.begin() + 1, plan.ids.begin() + plan.count);
        return plan;
    }

    Plan choose(const Query &query) {
        // The optimized N-cache has no pinned sublist. Every current member
        // is evictable. Remove stale candidates lazily when they reach the root.
        auto hot = candidates.top();
        while (hot && !nodes->contains(metadata.node_at(hot->second))) {
            candidates.erase(hot->second);
            hot = candidates.top();
        }
        const auto cold = victims.top();
        if (hot && (resident.size() < capacity_pages || (cold && hot->first > cold->first))) {
            return members(metadata.node_at(hot->second), resident.size() < capacity_pages
                ? Metadata::kInvalid : metadata.node_at(cold->second));
        }
        for (const auto &record : query.records) {
            auto it = resident.find(record.node);
            if (it == resident.end()) continue;
            auto update = members(record.node, record.node);
            if (update.count && (update.count != it->second->count || update.ids != it->second->ids)) return update;
        }
        return {};
    }

    static uint64_t hash_page(const Bytes &image) {
        uint64_t hash = 14695981039346656037ULL;
        for (unsigned char byte : image.data) hash = (hash ^ byte) * 1099511628211ULL;
        return hash;
    }

    void verify_disk() {
        std::unordered_set<uint64_t> slots_seen;
        for (auto &entry : resident) {
            const auto &page = *entry.second;
            Bytes bytes;
            if (!page.written || page.owner() != entry.first || page.pos >= capacity_pages ||
                !slots_seen.insert(page.pos).second ||
                pread(page_file(page.pos), bytes.data, block, page_offset(page.pos)) != block ||
                hash_page(bytes) != page.checksum)
                throw std::runtime_error("resident seed page audit failed");
        }
        if (resident.size() != allocated || victims.size() != allocated ||
            writes != inserts + replacements + refreshes)
            throw std::logic_error("heap or write accounting mismatch");
        std::cout << "verified_heap_pages=" << slots_seen.size() << std::endl;
    }

public:
    template <typename ReadRecord> void commit(const Query &query, int worker, ReadRecord load) {
        std::unique_lock policy(policy_mu);
        observe(query);
        // Other queries can keep collecting heat while the builder gathers records.
        std::unique_lock builder(assembly_mu, std::try_to_lock);
        if (!builder) return;
        auto plan = choose(query);
        if (!plan.count) return;
        policy.unlock();
        Image image{std::allocate_shared<Bytes>(std::pmr::polymorphic_allocator<Bytes>{&write_images}),
                    plan.count, worker};
        for (unsigned i = 0; i < plan.count; ++i) {
            auto id = plan.ids[i];
            char *dst = image.bytes->data + i * width;
            auto it = query.index.find(id);
            if (it != query.index.end())
                std::memcpy(dst, query.records[it->second].data.data(), width);
            else if (!nodes->peek(id, dst)) {
                load(id, dst);
                ++fill_reads;
            }
        }

        policy.lock();
        // Assembly may have overlapped an eviction of the candidate's M slot, a
        // changed edge set, or a hotter candidate. Revalidate before publishing.
        const auto current = choose(query);
        if (current.seed != plan.seed || current.victim != plan.victim ||
            current.count != plan.count || current.ids != plan.ids) return;
        auto page = std::make_shared<Page>();
        page->ids = plan.ids;
        page->count = plan.count;
        page->generation = ++generation;
        if (audit) page->checksum = hash_page(*image.bytes);
        {
            std::unique_lock directory(directory_mu);
            if (plan.victim != Metadata::kInvalid) {
                auto old = resident.find(plan.victim);
                // Only overwrite an idle slot whose previous disk write completed.
                if (old->second.use_count() != 1 || !old->second->written.load(std::memory_order_acquire)) {
                    ++busy;
                    return;
                }
                page->pos = old->second->pos;
                resident.erase(old);
            } else {
                page->pos = allocated++;
            }
            auto &state = io_state(page.get());
            { std::lock_guard lock(state.mu); state.dirty.emplace(page.get(), image); }
            publish(page.get(), image, worker);
            resident.emplace(plan.seed, page);
        }
        if (plan.seed == plan.victim) {
            ++refreshes;
        } else {
            if (plan.victim != Metadata::kInvalid) {
                ++replacements;
                victims.erase(metadata.slot_of(plan.victim));
                metadata.set_evictable(plan.victim, true);
                index_seed(plan.victim);
            } else {
                ++inserts;
            }
            metadata.set_evictable(plan.seed, false);
            candidates.erase(metadata.slot_of(plan.seed));
            index_seed(plan.seed);
        }
        policy.unlock();
        enqueue(page.get());
    }
};
}
