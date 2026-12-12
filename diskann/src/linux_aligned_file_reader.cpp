#include "rotation_trial.h"
// Copyright (c) Microsoft Corporation. All rights reserved.
// Licensed under the MIT license.

#include "linux_aligned_file_reader.h"
#include "neighborcache_lock_metrics.h"

#include <cassert>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <exception>
#include <iostream>
#include <mutex>
#include <vector>
#include "tsl/robin_map.h"
#include "utils.h"
#include "linux_read_recovery.h"
#define MAX_EVENTS 128

thread_local uint64_t LinuxAlignedFileReader::replica_reads = 0;

namespace
{
// This benchmark uses one 4 KiB graph and may open additional, unstriped files.
void prepare_page_read(struct iocb *cb, int fd, const AlignedRead &read, int graph_even, int graph_odd) {
    auto offset = read.offset;
    if (fd == graph_even && graph_odd >= 0) {
        if (read.len != 4096 || (offset & 4095))
            throw std::runtime_error("two-disk graph benchmark expects one aligned 4 KiB sector");
        const uint64_t page = offset >> 12;
        fd = (page & 1) ? graph_odd : graph_even;
        offset = (page >> 1) * 4096;
    }
    io_prep_pread(cb, fd, read.buf, read.len, offset);
}
typedef struct io_event io_event_t;
typedef struct iocb iocb_t;

enum NeighborCacheLatClass : int
{
    kLatReq4k = 0,
    kLatReq8k,
    kLatReqOther,
    kLatBatchNo8k,
    kLatBatchWith8k,
    kLatClassCount
};
constexpr int kLatBins = 4096;
struct NeighborCacheLatAcc
{
    uint64_t bins[kLatClassCount][kLatBins] = {};
    uint64_t sum_ns[kLatClassCount] = {};
};
bool neighborcache_lat_on()
{
#if NEIGHBORCACHE_ENABLE_PROFILING
    static const bool on = [] {
        const char *v = std::getenv("NEIGHBORCACHE_IO_LAT_PROFILE");
        return v != nullptr && std::strcmp(v, "0") != 0;
    }();
    return on;
#else
    return false;
#endif
}
std::mutex &neighborcache_lat_mu()
{
    static std::mutex mu;
    return mu;
}
std::vector<NeighborCacheLatAcc *> &neighborcache_lat_registry()
{
    static std::vector<NeighborCacheLatAcc *> reg;
    return reg;
}
NeighborCacheLatAcc &neighborcache_lat_acc()
{
    thread_local NeighborCacheLatAcc *acc = [] {
        auto *a = new NeighborCacheLatAcc();
        std::lock_guard<std::mutex> lock(neighborcache_lat_mu());
        neighborcache_lat_registry().push_back(a);
        return a;
    }();
    return *acc;
}
uint64_t neighborcache_lat_now_ns()
{
    timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return static_cast<uint64_t>(ts.tv_sec) * 1000000000ull + static_cast<uint64_t>(ts.tv_nsec);
}
void neighborcache_lat_record(int cls, uint64_t ns)
{
    NeighborCacheLatAcc &acc = neighborcache_lat_acc();
    uint64_t us = ns / 1000;
    if (us >= static_cast<uint64_t>(kLatBins))
        us = kLatBins - 1;
    acc.bins[cls][us]++;
    acc.sum_ns[cls] += ns;
}

// Reaps completions one at a time so each request gets its own completion timestamp.
bool neighborcache_lat_wait(io_context_t ctx, struct iocb *cb, uint64_t n_ops, std::vector<io_event_t> &evts, uint64_t t0)
{
    uint64_t done = 0;
    uint64_t t_last = t0;
    bool has8k = false;
    while (done < n_ops)
    {
        const int64_t ret = io_getevents(ctx, 1, (int64_t)(n_ops - done), evts.data(), nullptr);
        if (ret == -EINTR)
            continue;
        if (ret <= 0)
            return false;
        const uint64_t t = neighborcache_lat_now_ns();
        for (int64_t e = 0; e < ret; ++e)
        {
            const struct iocb *obj = evts[e].obj;
            const size_t len = obj->u.c.nbytes;
            const int cls = len == 4096 ? kLatReq4k : (len == 8192 ? kLatReq8k : kLatReqOther);
            if (len > 4096)
                has8k = true;
            neighborcache_lat_record(cls, t - t0);
        }
        t_last = t;
        done += static_cast<uint64_t>(ret);
    }
    (void)cb;
    neighborcache_lat_record(has8k ? kLatBatchWith8k : kLatBatchNo8k, t_last - t0);
    return true;
}

// A signal can interrupt a blocking wait before all submitted reads complete.
// Keep the iocbs/buffers alive and reap the remainder; never resubmit completed IO.
int64_t wait_for_events(io_context_t ctx, uint64_t n_ops, std::vector<io_event_t> &evts)
{
    uint64_t done = 0;
    while (done < n_ops)
    {
        const int64_t ret = io_getevents(ctx, n_ops - done, n_ops - done, evts.data() + done, nullptr);
        if (ret == -EINTR)
            continue;
        if (ret <= 0)
            return ret;
        done += static_cast<uint64_t>(ret);
    }
    return static_cast<int64_t>(done);
}

void execute_io(io_context_t ctx, int fd, std::vector<AlignedRead> &read_reqs, int odd_fd, uint64_t n_retries = 0)
{
#ifdef DEBUG
    for (auto &req : read_reqs)
    {
        assert(IS_ALIGNED(req.len, 512));
        // std::cout << "request:"<<req.offset<<":"<<req.len << std::endl;
        assert(IS_ALIGNED(req.offset, 512));
        assert(IS_ALIGNED(req.buf, 512));
        // assert(malloc_usable_size(req.buf) >= req.len);
    }
#endif

    // break-up requests into chunks of size MAX_EVENTS each
    uint64_t n_iters = ROUND_UP(read_reqs.size(), MAX_EVENTS) / MAX_EVENTS;
    for (uint64_t iter = 0; iter < n_iters; iter++)
    {
        uint64_t n_ops = std::min((uint64_t)read_reqs.size() - (iter * MAX_EVENTS), (uint64_t)MAX_EVENTS);
        std::vector<iocb_t *> cbs(n_ops, nullptr);
        std::vector<io_event_t> evts(n_ops);
        std::vector<struct iocb> cb(n_ops);
        for (uint64_t j = 0; j < n_ops; j++)
        {
            prepare_page_read(cb.data() + j, fd, read_reqs[j + iter * MAX_EVENTS], fd, odd_fd);
        }

        // initialize `cbs` using `cb` array
        //

        for (uint64_t i = 0; i < n_ops; i++)
        {
            cbs[i] = cb.data() + i;
        }

        uint64_t n_tries = 0;
        while (n_tries <= n_retries)
        {
            // issue reads
            const bool lat = neighborcache_lat_on();
            const uint64_t t0 = lat ? neighborcache_lat_now_ns() : 0;
            int64_t ret = io_submit(ctx, (int64_t)n_ops, cbs.data());
            // if requests didn't get accepted
            if (ret != (int64_t)n_ops)
            {
                std::cerr << "io_submit() failed; returned " << ret << ", expected=" << n_ops << ", ernno=" << errno
                          << "=" << ::strerror(-ret) << ", try #" << n_tries + 1;
                std::cout << "ctx: " << ctx << "\n";
                exit(-1);
            }
            else
            {
                // wait on io_getevents
                if (lat)
                    ret = neighborcache_lat_wait(ctx, cb.data(), n_ops, evts, t0) ? (int64_t)n_ops : -1;
                else
                    ret = wait_for_events(ctx, n_ops, evts);
                // if requests didn't complete
                if (ret != (int64_t)n_ops)
                {
                    std::cerr << "io_getevents() failed; returned " << ret << ", expected=" << n_ops
                              << ", ernno=" << errno << "=" << ::strerror(-ret) << ", try #" << n_tries + 1;
                    exit(-1);
                }
                else
                {
                    break;
                }
            }
        }
        // disabled since req.buf could be an offset into another buf
        /*
        for (auto &req : read_reqs) {
          // corruption check
          assert(malloc_usable_size(req.buf) >= req.len);
        }
        */
    }
}

void execute_io_multi(io_context_t ctx, std::vector<FdAlignedRead> &read_reqs, int graph_fd, int odd_fd,
                      const std::function<void()> &work, const std::function<void()> &while_pending, uint64_t n_retries = 0)
{
    if (read_reqs.empty())
        return;
    uint64_t n_iters = ROUND_UP(read_reqs.size(), MAX_EVENTS) / MAX_EVENTS;
    for (uint64_t iter = 0; iter < n_iters; iter++)
    {
        uint64_t n_ops = std::min((uint64_t)read_reqs.size() - (iter * MAX_EVENTS), (uint64_t)MAX_EVENTS);
        std::vector<iocb_t *> cbs(n_ops, nullptr);
        std::vector<io_event_t> evts(n_ops);
        std::vector<struct iocb> cb(n_ops);
        for (uint64_t j = 0; j < n_ops; j++)
        {
            const FdAlignedRead &fr = read_reqs[j + iter * MAX_EVENTS];
            prepare_page_read(cb.data() + j, fr.fd, fr.read, graph_fd, odd_fd);
        }
        for (uint64_t i = 0; i < n_ops; i++)
            cbs[i] = cb.data() + i;

        uint64_t n_tries = 0;
        while (n_tries <= n_retries)
        {
            const bool lat = neighborcache_lat_on();
            const uint64_t t0 = lat ? neighborcache_lat_now_ns() : 0;
            int64_t ret = io_submit(ctx, (int64_t)n_ops, cbs.data());
            if (ret != (int64_t)n_ops)
            {
                std::cerr << "io_submit(multi) failed; returned " << ret << ", expected=" << n_ops << std::endl;
                exit(-1);
            }
            std::exception_ptr work_error;
            if (iter == 0 && work)
            {
                try { work(); }
                catch (...) { work_error = std::current_exception(); }
            }
            if (iter == 0 && while_pending && !work_error && !lat) {
                timespec zero{};
                long done;
                do { done=io_getevents(ctx,0,n_ops,evts.data(),&zero); } while(done==-EINTR);
                if(done<0) throw std::runtime_error("neighbor completion poll failed");
                if(static_cast<uint64_t>(done)<n_ops) {
                    try { while_pending(); }
                    catch (...) { work_error=std::current_exception(); }
                    const auto remaining=n_ops-done;
                    auto got=wait_for_events(ctx,remaining,evts);
                    ret=got<0 ? got : done+got;
                } else ret=done;
            } else if (lat)
                ret = neighborcache_lat_wait(ctx, cb.data(), n_ops, evts, t0) ? (int64_t)n_ops : -1;
            else
                ret = wait_for_events(ctx, n_ops, evts);
            if (ret != (int64_t)n_ops)
            {
                std::cerr << "io_getevents(multi) failed; returned " << ret << ", expected=" << n_ops << std::endl;
                exit(-1);
            }
            if (work_error)
                std::rethrow_exception(work_error);
            break;
        }
    }
}
} // namespace

LinuxAlignedFileReader::LinuxAlignedFileReader()
{
    this->file_desc = -1;
}

LinuxAlignedFileReader::~LinuxAlignedFileReader()
{
    close();
}

io_context_t &LinuxAlignedFileReader::get_ctx()
{
    std::unique_lock<std::mutex> lk(ctx_mut);
    // perform checks only in DEBUG mode
    if (ctx_map.find(std::this_thread::get_id()) == ctx_map.end())
    {
        std::cerr << "bad thread access; returning -1 as io_context_t" << std::endl;
        return this->bad_ctx;
    }
    else
    {
        return ctx_map[std::this_thread::get_id()];
    }
}

void LinuxAlignedFileReader::register_thread()
{
    auto my_id = std::this_thread::get_id();
    std::unique_lock<std::mutex> lk(ctx_mut);
    if (ctx_map.find(my_id) != ctx_map.end())
    {
        std::cerr << "multiple calls to register_thread from the same thread" << std::endl;
        return;
    }
    io_context_t ctx = 0;
    int ret = io_setup(MAX_EVENTS, &ctx);
    if (ret != 0)
    {
        lk.unlock();
        if (ret == -EAGAIN)
        {
            std::cerr << "io_setup() failed with EAGAIN: Consider increasing /proc/sys/fs/aio-max-nr" << std::endl;
        }
        else
        {
            std::cerr << "io_setup() failed; returned " << ret << ": " << ::strerror(-ret) << std::endl;
        }
    }
    else
    {
        diskann::cout << "allocating ctx: " << ctx << " to thread-id:" << my_id << std::endl;
        ctx_map[my_id] = ctx;
    }
    lk.unlock();
}

void LinuxAlignedFileReader::deregister_thread()
{
    auto my_id = std::this_thread::get_id();
    std::unique_lock<std::mutex> lk(ctx_mut);
    assert(ctx_map.find(my_id) != ctx_map.end());

    lk.unlock();
    io_context_t ctx = this->get_ctx();
    if (recovery) recovery->release_worker(ctx);
    io_destroy(ctx);
    //  assert(ret == 0);
    lk.lock();
    ctx_map.erase(my_id);
    std::cerr << "returned ctx from thread-id:" << my_id << std::endl;
    lk.unlock();
}

void LinuxAlignedFileReader::deregister_all_threads()
{
    std::unique_lock<std::mutex> lk(ctx_mut);
    for (auto x = ctx_map.begin(); x != ctx_map.end(); x++)
    {
        io_context_t ctx = x.value();
        if (recovery) recovery->release_worker(ctx);
        io_destroy(ctx);
        //  assert(ret == 0);
        //  lk.lock();
        //  ctx_map.erase(my_id);
        //  std::cerr << "returned ctx from thread-id:" << my_id << std::endl;
    }
    ctx_map.clear();
    //  lk.unlock();
}

void LinuxAlignedFileReader::open(const std::string &fname)
{
    int flags = O_DIRECT | O_RDONLY | O_LARGEFILE;
    const char* logical = std::getenv("MERIT_GRAPH_LOGICAL");
    if (logical && fname == logical) {
        const char* even = std::getenv("MERIT_GRAPH_EVEN");
        const char* odd = std::getenv("MERIT_GRAPH_ODD");
        if (!even || !odd) throw std::invalid_argument("Both graph stripe paths are required");
        file_desc = ::open(even, flags);
        if (file_desc < 0) throw std::runtime_error("Cannot open even graph stripe");
        odd_fd = ::open(odd, flags);
        if (odd_fd < 0) {
            close();
            throw std::runtime_error("Cannot open odd graph stripe");
        }
        const char *full = std::getenv("MERIT_RESCUE_GRAPH_FULL");
        const char *odd_copy = std::getenv("MERIT_RESCUE_GRAPH_ODD");
        if (full || odd_copy) {
            try {
                if (!full || !odd_copy) throw std::invalid_argument("Set both MERIT_RESCUE_GRAPH_FULL and MERIT_RESCUE_GRAPH_ODD");
                recovery = std::make_unique<LinuxReadRecovery>(file_desc,odd_fd,full,odd_copy);
            } catch (...) {
                close();
                throw;
            }
            std::cerr << "Dual-SSD read recovery enabled (190 us)" << std::endl;
        }
        std::cerr << "Serving direct graph reads from even/odd stripes" << std::endl;
    } else {
        this->file_desc = ::open(fname.c_str(), flags);
    }
    // error checks
    assert(this->file_desc != -1);
    std::cerr << "Opened file : " << fname << std::endl;
}

void LinuxAlignedFileReader::close()
{
    recovery.reset();
    if (odd_fd >= 0) ::close(odd_fd);
    if (file_desc >= 0) ::close(file_desc);
    odd_fd = file_desc = -1;
}

void LinuxAlignedFileReader::read(std::vector<AlignedRead> &read_reqs, io_context_t &ctx, bool async)
{
    if (async == true)
    {
        diskann::cout << "Async currently not supported in linux." << std::endl;
    }
    assert(this->file_desc != -1);
    if (recovery && read_reqs.size() <= 8) {
        std::vector<FdAlignedRead> pages;
        pages.reserve(read_reqs.size());
        for (auto& r : read_reqs) pages.emplace_back(file_desc,r.offset,r.len,r.buf);
        if (recovery->read(pages,ctx,{},replica_reads)) return;
    }
    execute_io(ctx, this->file_desc, read_reqs, odd_fd);
}

void LinuxAlignedFileReader::read_multi(std::vector<FdAlignedRead> &read_reqs, io_context_t &ctx)
{
    read_multi_with_work(read_reqs,ctx,{});
}

void LinuxAlignedFileReader::read_multi_with_work(std::vector<FdAlignedRead> &reqs, IOContext &ctx,
                                                 const std::function<void()> &work, const std::function<void()> &while_pending)
{
    uint64_t t=rotation_trial::now();
    if (!(recovery && recovery->read(reqs,ctx,work,replica_reads)))
        execute_io_multi(ctx, reqs, file_desc, odd_fd, work, while_pending);
    uint64_t z = rotation_trial::now();
    bool d7 = reqs.size()==7 && std::all_of(reqs.begin(),reqs.end(),[](const auto& r){return r.member_ids!=nullptr;});
    rotation_trial::record(t,z,d7);
}

void neighborcache_io_latency_report()
{
    if (!neighborcache_lat_on())
        return;
    static std::vector<uint64_t> bins[kLatClassCount];
    uint64_t sum_ns[kLatClassCount] = {};
    for (int c = 0; c < kLatClassCount; ++c)
        bins[c].assign(kLatBins, 0);
    {
        std::lock_guard<std::mutex> lock(neighborcache_lat_mu());
        for (NeighborCacheLatAcc *a : neighborcache_lat_registry())
            for (int c = 0; c < kLatClassCount; ++c)
            {
                sum_ns[c] += a->sum_ns[c];
                for (int b = 0; b < kLatBins; ++b)
                    bins[c][b] += a->bins[c][b];
            }
    }
    static const char *names[kLatClassCount] = {"req_4k", "req_8k", "req_other", "batch_no8k", "batch_with8k"};
    for (int c = 0; c < kLatClassCount; ++c)
    {
        uint64_t n = 0;
        for (uint64_t v : bins[c])
            n += v;
        if (n == 0)
            continue;
        auto pct = [&](double p) {
            const uint64_t target = static_cast<uint64_t>(p * static_cast<double>(n));
            uint64_t acc = 0;
            for (int b = 0; b < kLatBins; ++b)
            {
                acc += bins[c][b];
                if (acc > target)
                    return b;
            }
            return kLatBins - 1;
        };
        std::cout << "NEIGHBORCACHE io_lat " << names[c] << ": n=" << n << " mean_us=" << (sum_ns[c] / 1000.0 / n)
                  << " p50=" << pct(0.50) << " p90=" << pct(0.90) << " p99=" << pct(0.99)
                  << " p999=" << pct(0.999) << std::endl;
    }
}
