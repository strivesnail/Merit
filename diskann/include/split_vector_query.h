#pragma once
#include <libaio.h>
#include <array>
#include <chrono>
#include <cstdlib>
#include <deque>
#include <memory>
#include <vector>
#include <thread>
#include <algorithm>
#include <stdexcept>

namespace diskann {
struct SplitCounters {
    std::atomic<uint64_t> vectors{0}, reads{0}, staging{0}, tail_ns{0}, waits_ns{0}, past_beam{0};
    std::atomic<uint64_t> adj_reads{0}, uses{0}, multi{0};
    std::array<std::atomic<uint64_t>,9> submit_sizes{};
    std::atomic<unsigned> max_inflight{0};
    std::atomic<uint64_t> window_polls{0},window_pages{0},window_scores{0},window_ns{0};
    std::atomic<uint64_t> early_reads{0}, ready_at_expansion{0};
    ~SplitCounters() {
        std::cout<<"split_io vectors="<<vectors<<" reads="<<reads<<" staging="<<staging
                 <<" tail_ns="<<tail_ns<<" wait_ns="<<waits_ns<<" outstanding_at_next_beam="<<past_beam
                 <<" adj_reads="<<adj_reads<<" uses="<<uses<<" multi="<<multi<<" max_inflight="<<max_inflight;
        for(unsigned i=1; i<submit_sizes.size(); ++i) std::cout<<" batch"<<i<<"="<<submit_sizes[i];
        std::cout<<" window_polls="<<window_polls<<" window_pages="<<window_pages
                 <<" early_reads="<<early_reads<<" ready_at_expansion="<<ready_at_expansion<<" window_scores="<<window_scores<<" window_ns="<<window_ns<<std::endl;
    }
};
inline SplitCounters split_counters;
class SplitVectorQuery {
    static constexpr unsigned depth = 8;
    struct Context {
        io_context_t ctx{};
        Context(){if(io_setup(depth,&ctx)!=0)throw std::runtime_error("split io_setup");}
        ~Context(){io_destroy(ctx);}
    };
    static io_context_t context(){thread_local Context io;return io.ctx;}
    struct alignas(4096) Buffer {char bytes[4096];};
    struct Target {size_t result; unsigned offset; bool admit;};
    struct Batch {
        PathSeedCache::VectorAddress addr;
        std::unique_ptr<Buffer> data;
        std::vector<Target> targets;
        bool done=false;
        iocb control{};
    };
    std::deque<Batch> pages;
    unsigned outstanding=0, peak=0;
    std::array<uint64_t,depth+1> submit_sizes{};
    static unsigned submit_limit() {
        static const unsigned value=[] {
            auto* raw=std::getenv("MERIT_VECTOR_SUBMIT_LIMIT");
            if(!raw || std::string(raw)=="8") return depth;
            if(std::string(raw)=="1") return 1u;
            throw std::invalid_argument("vector submit limit must be 1 or 8");
        }();
        return value;
    }
    size_t next=0;

    static uint64_t now(){return std::chrono::duration_cast<std::chrono::nanoseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count();}
    template<class Finish> void reap(bool wait, Finish& finish, unsigned limit=depth) {
        if(!outstanding) return;
        std::array<io_event,depth> events;
        timespec zero{};
        long n;
        const auto start=wait ? now() : 0;
        do { n=io_getevents(context(),1,std::min(outstanding,limit),events.data(),wait ? nullptr : &zero); }
        while(n==-EINTR);
        if(wait) wait_ns+=now()-start;
        if(n<0 || (wait && n==0)) throw std::runtime_error("split vector completion failed");
        outstanding-=static_cast<unsigned>(n);
        for(long i=0; i<n; ++i) {
            auto& e=events[i];
            if(e.res!=4096 || e.res2!=0) throw std::runtime_error("split vector read failed");
            auto& page=*static_cast<Batch*>(e.data);
            page.done=true;
            for(const auto& t:page.targets) finish(t.result,page.data->bytes+t.offset,t.admit);
        }
    }
    void submit_ready() {
        std::array<iocb*,depth> requests;
        while(next<pages.size() && outstanding<depth) {
            const auto count=std::min<size_t>({pages.size()-next,depth-outstanding,submit_limit()});
            for(size_t i=0; i<count; ++i) {
                auto& page=pages[next+i];
                io_prep_pread(&page.control,page.addr.fd,page.data->bytes,4096,page.addr.offset);
                page.control.data=&page;
                requests[i]=&page.control;
            }
            long accepted;
            do { accepted=io_submit(context(),count,requests.data()); } while(accepted==-EINTR);
            if(accepted==-EAGAIN || accepted==0) return;
            if(accepted<0) throw std::runtime_error("split vector submit failed");
            next+=accepted;
            reads+=accepted;
            outstanding+=accepted;
            peak=std::max(peak,outstanding);
            ++submit_sizes[accepted];
        }
    }
public:
    static bool deferred(){
        static const bool value=[](){auto mode=std::getenv("MERIT_SPLIT_SCHEDULE");return mode && std::string(mode)=="deferred";}();
        return value;
    }
    uint64_t early_reads=0,ready_at_expansion=0;
    uint64_t reads=0, vectors=0, staging=0, wait_ns=0, tail_ns=0, past_beam=0;
    std::unordered_map<uint64_t,unsigned> consumed;
    ~SplitVectorQuery(){
        if(early_reads)split_counters.early_reads.fetch_add(early_reads,std::memory_order_relaxed);
        if(ready_at_expansion)split_counters.ready_at_expansion.fetch_add(ready_at_expansion,std::memory_order_relaxed);
        if(polls){
            split_counters.window_polls+=polls;
            split_counters.window_pages+=window_pages;
            split_counters.window_scores+=window_scores;
            split_counters.window_ns+=window_ns;
        }
        auto discard=[](size_t,const char*,bool){};
        while(outstanding){try{reap(true,discard);}catch(...){std::terminate();}}
        for(unsigned i=1; i<=depth; ++i)
            if(submit_sizes[i]) split_counters.submit_sizes[i].fetch_add(submit_sizes[i],std::memory_order_relaxed);
        auto high=split_counters.max_inflight.load(std::memory_order_relaxed);
        while(peak>high && !split_counters.max_inflight.compare_exchange_weak(high,peak,std::memory_order_relaxed)) {}
        split_counters.reads+=reads;split_counters.vectors+=vectors;split_counters.staging+=staging;
        split_counters.waits_ns+=wait_ns;split_counters.tail_ns+=tail_ns;split_counters.past_beam+=past_beam;
        uint64_t uses=0,multi=0;
        for(auto it:consumed){uses+=it.second;multi+=it.second>=2;}
        split_counters.adj_reads+=consumed.size();split_counters.uses+=uses;split_counters.multi+=multi;
    }
    struct Ticket {
        Batch* page=nullptr;
        unsigned offset=0;
    };

    // The deque owns every page through query completion, including completed reads.
    Ticket locate(const PathSeedCache::VectorAddress& addr) {
        for(auto& page:pages)
            if(page.addr.fd==addr.fd && page.addr.offset==addr.offset)
                return {&page,addr.slot_offset};
        pages.push_back({addr,std::make_unique<Buffer>(),{},false});
        return {&pages.back(),addr.slot_offset};
    }

    Ticket prepare(PathSeedCache& cache,uint64_t pos,unsigned slot) {
        PathSeedCache::VectorAddress addr{};
        if(!cache.vector_address(pos,slot,nullptr,addr))return {};
        return locate(addr);
    }

    void submit_before_graph() {
        auto before=reads;
        submit_ready();
        early_reads+=reads-before;
    }

    template<class Finish>
    void request(Ticket ticket,PathSeedCache& cache,uint64_t pos,unsigned slot,
                 size_t idx,bool admit,char* dest,Finish& finish) {
        ++vectors;
        if(!ticket.page){
            // Resolve a page that was still staged when this beam was selected.
            PathSeedCache::VectorAddress addr{};
            if(!cache.vector_address(pos,slot,dest,addr)){
                ++staging;
                finish(idx,dest,admit);
                return;
            }
            ticket=locate(addr);
        }
        if(ticket.page->done){
            ++ready_at_expansion;
            finish(idx,ticket.page->data->bytes+ticket.offset,admit);
        }else ticket.page->targets.push_back({idx,ticket.offset,admit});
    }
    template<class Finish>void progress(bool drain,Finish& finish){
        if(outstanding) reap(false,finish);
        for(;;){
            submit_ready();
            if(!drain || (!outstanding && next==pages.size())) return;
            if(outstanding) reap(true,finish);
            else std::this_thread::yield();
        }
    }
    static unsigned window_limit() {
        static const unsigned limit=[] {
            auto s=std::getenv("MERIT_WINDOW_PAGES");
            if(!s || std::string(s)=="0") return 0u;
            if(std::string(s)=="2") return 2u;
            if(std::string(s)=="8") return 8u;
            throw std::invalid_argument("unknown window size");
        }();
        return limit;
    }
    bool window_available() const { return outstanding && window_limit(); }
    template<class Finish> void window(Finish& finish) {
        ++polls;
        auto start=now();
        auto previous=outstanding;
        auto score=[&](size_t idx,const char* data,bool insert){
            finish(idx,data,insert);
            ++window_scores;
        };
        reap(false,score,window_limit());
        window_pages+=previous-outstanding;
        window_ns+=now()-start;
    }
    uint64_t polls=0,window_pages=0,window_scores=0,window_ns=0;
    void begin_beam(){past_beam+=outstanding!=0;}
    template<class Finish>void finish_tail(Finish& finish){
        if(!outstanding && next==pages.size())return;
        auto t=now();progress(true,finish);tail_ns+=now()-t;
    }
};
}
