#pragma once

#include "percentile_stats.h"
#include "timer.h"
#include <cerrno>
#include <libaio.h>
#include <stdexcept>
#include <system_error>
#include <vector>

namespace diskann::pipeline
{
constexpr unsigned page_bytes = 4096;
constexpr unsigned expansions_per_refill = 2;

// One queue borrows the search thread's AIO context. Only the accepted prefix
// of a partially submitted batch is in flight. Reap it before releasing slots.
class Queue
{
    io_context_t ctx;
    std::vector<io_event> events;
    unsigned pending = 0;

    int collect(bool wait) noexcept
    {
        timespec zero{};
        int n;
        do
        {
            n = io_getevents(ctx, wait ? 1 : 0, pending, events.data(), wait ? nullptr : &zero);
        } while (n == -EINTR);
        if (n > 0)
            pending -= n;
        return n;
    }

  public:
    Queue(io_context_t context, unsigned depth) : ctx(context), events(depth) {}
    Queue(const Queue &) = delete;
    Queue &operator=(const Queue &) = delete;
    ~Queue()
    {
        while (pending)
        {
            // A broken context cannot safely return outstanding buffers to the pool.
            if (collect(true) < 0)
                std::terminate();
        }
    }

    void submit(iocb **requests, unsigned count)
    {
        while (count)
        {
            int n = io_submit(ctx, count, requests);
            if (n == -EINTR)
                continue;
            if (n <= 0)
                throw std::system_error(n ? -n : EAGAIN, std::generic_category(), "pipe io_submit");
            pending += n;
            count -= n;
            requests += n;
        }
    }

    template <class Done> void poll(bool wait, Done done)
    {
        if (!pending)
            return;
        const int n = collect(wait);
        if (n < 0)
            throw std::system_error(-n, std::generic_category(), "pipe io_getevents");
        for (int i = 0; i < n; ++i)
        {
            const auto &event = events[i];
            if (event.res != page_bytes || event.res2)
                throw std::runtime_error("Failed or short 4 KiB pipeline read");
            done(event.data);
        }
    }
};

// One stable slot per outstanding or ready candidate. The I/O leader owns
// the iocb. Joined D-cache consumers keep their own reference to the image.
template <class Entry, class Cache, class Candidates, class Lookup, class GraphRead, class Expand>
void search(io_context_t ctx, unsigned width, Cache &cache, int worker, Candidates &candidates, Lookup lookup,
            GraphRead graph_read, Expand expand, QueryStats *stats)
{
    struct Slot
    {
        Entry node{};
        typename Cache::Location loc;
        iocb cb{};
        Slot *waiting = nullptr;
        bool active = false;
    };
    std::vector<Slot> slots(width);
    std::vector<iocb *> batch;
    batch.reserve(width);
    Queue queue(ctx, width);
    unsigned active = 0, ready = 0;

    auto complete = [&](void *data) {
        auto *leader = static_cast<Slot *>(data);
        if (leader->loc.p)
            cache.publish_external(leader->loc, worker);
        for (auto &s : slots)
        {
            if (s.waiting != leader)
                continue;
            if (s.loc.p)
                s.node.record = cache.finish_external(s.loc);
            s.waiting = nullptr;
            ++ready;
        }
    };

    auto issue = [&](Slot &s, size_t i) {
        s.active = true;
        ++active;
        s.node.candidate = candidates.closest_unexpanded();
        s.loc = lookup(s.node, i);
        if (s.node.resident)
        {
            ++ready;
            return;
        }
        if (stats)
            ++stats->n_ios;
        if (s.loc.p)
        {
            if (stats)
                ++stats->n_neighborcache_dyn_hits;
            for (auto &owner : slots)
            {
                if (owner.waiting == &owner && owner.loc.p && cache.share_external(owner.loc, s.loc))
                {
                    s.waiting = &owner;
                    return;
                }
            }
            int fd;
            uint64_t offset;
            cache.prepare_external(s.loc, worker, fd, offset);
            io_prep_pread(&s.cb, fd, s.loc.image.bytes->data, page_bytes, offset);
            if (stats)
            {
                ++stats->n_neighborcache_dyn_disk_reads;
                ++stats->n_neighborcache_disk_reads;
            }
        }
        else
            graph_read(s.node, i, s.cb);
        s.waiting = &s;
        s.cb.data = &s;
        batch.push_back(&s.cb);
    };

    Timer timer;
    while (active || candidates.has_unexpanded_node())
    {
        batch.clear();
        for (size_t i = 0; i < slots.size() && active < width && candidates.has_unexpanded_node(); ++i)
            if (!slots[i].active)
                issue(slots[i], i);
        timer.reset();
        if (!batch.empty())
        {
            queue.submit(batch.data(), batch.size());
            if (stats)
            {
                stats->n_disk_reads += batch.size();
                stats->n_4k += batch.size();
                ++stats->n_hops; // Submission groups in this mode.
            }
        }
        // Block only when no resident or completed candidate can be expanded.
        queue.poll(!ready, complete);
        if (stats)
            stats->io_us += timer.elapsed();
        for (unsigned n = 0; n < expansions_per_refill && ready; ++n)
        {
            Slot *best = nullptr;
            for (auto &s : slots)
                if (s.active && !s.waiting && (!best || s.node.candidate < best->node.candidate))
                    best = &s;
            if (!best)
                throw std::logic_error("Pipeline ready count mismatch");
            expand(best->node, !best->node.resident && !best->loc.p);
            *best = Slot{};
            --active;
            --ready;
        }
    }
}
} // namespace diskann::pipeline
