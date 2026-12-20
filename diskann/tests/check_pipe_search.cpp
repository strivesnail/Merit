// Deterministic AIO double. No disk I/O is issued.
#include "pipe_search.h"
#include <cassert>
#include <vector>

static std::vector<iocb *> inflight;
static bool interrupt_submit, interrupt_poll, short_read, fail_second;

extern "C" int io_submit(io_context_t, long count, iocb **ios)
{
    assert(count > 0);
    if (interrupt_submit) { interrupt_submit = false; return -EINTR; }
    if (fail_second && !inflight.empty()) return -EIO;
    inflight.push_back(ios[0]);
    return 1;
}

extern "C" int io_getevents(io_context_t, long minimum, long count, io_event *events, timespec *timeout)
{
    assert(count == long(inflight.size()));
    if (interrupt_poll) { interrupt_poll = false; return -EINTR; }
    if (!minimum) { assert(timeout && !timeout->tv_nsec && !timeout->tv_sec); return 0; }
    assert(minimum == 1 && !timeout);
    events->data = inflight.back()->data;
    events->res = short_read ? 2048 : 4096;
    events->res2 = 0;
    inflight.pop_back();
    return 1;
}

// Two candidates share one D page. A third hits RAM and must expand
// before the outstanding page arrives, freeing a slot for the graph read.
struct TestCache
{
    struct Location
    {
        int p = 0;
        struct Image
        {
            struct Page { char data[4096]; } *bytes = nullptr;
        } image;
    };
    Location::Image::Page page{};
    int issued = 0, published = 0, completed = 0;

    void prepare_external(Location &loc, int, int &fd, uint64_t &offset)
    {
        ++issued;
        loc.image.bytes = &page;
        fd = 1;
        offset = 0;
    }
    bool share_external(const Location &src, Location &dst)
    {
        if (src.p != dst.p)
            return false;
        dst.image = src.image;
        return true;
    }
    void publish_external(const Location &, int) { ++published; }
    const char *finish_external(const Location &loc)
    {
        ++completed;
        assert(loc.image.bytes == &page);
        return page.data;
    }
};

void check_scheduler()
{
    struct Entry
    {
        int candidate;
        bool resident = false;
        const char *record = nullptr;
    };
    struct Candidates
    {
        int next = 0;
        bool has_unexpanded_node() const { return next < 4; }
        int closest_unexpanded() { return next++; }
    } candidates;
    TestCache cache;
    std::vector<int> order;
    auto lookup = [](Entry &entry, size_t) {
        entry.resident = entry.candidate == 2;
        return TestCache::Location{entry.candidate < 2 ? 1 : 0, {}};
    };
    auto graph_read = [](Entry &entry, size_t, iocb &) { assert(entry.candidate == 3); };
    auto expand = [&](const Entry &entry, bool base) {
        assert(base == (entry.candidate == 3));
        if (entry.candidate < 2)
            assert(entry.record == cache.page.data);
        order.push_back(entry.candidate);
    };
    diskann::QueryStats stats{};
    diskann::pipeline::search<Entry>(nullptr, 3, cache, 0, candidates, lookup, graph_read, expand, &stats);
    assert((order == std::vector<int>{2, 3, 0, 1}));
    assert(stats.n_disk_reads == 2 && stats.n_ios == 3);
    assert(cache.issued == 1 && cache.published == 1 && cache.completed == 2);
    assert(inflight.empty());
}

int main()
{
    check_scheduler();
    iocb a{}, b{};
    a.data = &a;
    b.data = &b;
    iocb *ops[]{&a, &b};
    interrupt_submit = interrupt_poll = true;
    {
        diskann::pipeline::Queue q(nullptr, 2);
        q.submit(ops, 2);
        q.poll(false, [](void *) { assert(false); });
        q.poll(true, [&](void *p) { assert(p == &b); });
        assert(inflight.size() == 1);
    }
    assert(inflight.empty());
    short_read = true;
    try {
        diskann::pipeline::Queue q(nullptr, 2);
        q.submit(ops, 2);
        q.poll(true, [](void *) { assert(false); });
        assert(false);
    } catch (const std::runtime_error &) {}
    assert(inflight.empty());
    short_read = false;
    fail_second = true;
    try {
        diskann::pipeline::Queue q(nullptr, 2);
        q.submit(ops, 2);
        assert(false);
    } catch (const std::system_error &e) { assert(e.code().value() == EIO); }
    assert(inflight.empty());
}
