#pragma once

#include "nc_huge_pages.h"
#include <algorithm>
#include <array>
#include <atomic>
#include <cerrno>
#include <condition_variable>
#include <cstdlib>
#include <deque>
#include <fcntl.h>
#include <fstream>
#include <iostream>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <string>
#include <sys/stat.h>
#include <thread>
#include <unistd.h>
#include <vector>

namespace diskann::fusion {
inline const char *required_path(const char *name) {
    const char *value = std::getenv(name);
    if (!value || !*value) throw std::invalid_argument(std::string("Missing ") + name);
    return value;
}

template<class T>
void load_array(const char *name, std::vector<T> &values) {
    std::ifstream in(required_path(name), std::ios::binary | std::ios::ate);
    const auto length = in.tellg();
    if (length < 0 || size_t(length) % sizeof(T))
        throw std::runtime_error(std::string("Invalid image array ") + name);
    const auto count = size_t(length) / sizeof(T);
    if (!count) return;
    values.reserve(count);
    advise_huge_pages(values.data(), size_t(length));
    values.resize(count);
    in.seekg(0);
    if (!in.read(reinterpret_cast<char *>(values.data()), length))
        throw std::runtime_error(std::string("Short read of ") + name);
}

// The page directory is immutable. The bitmap is only a hint; a reader
// must still acquire a shared page image under the corresponding shard lock.
struct OfflineImage {
    struct Tail { uint32_t node, parent, ref; };
    struct Lane {
        int fd = -1;
        ~Lane() { if (fd >= 0) ::close(fd); }
    };
    std::array<Lane, 3> stripe;
    std::vector<uint32_t> roots, offsets, refs;
    std::vector<Tail> fallback;
    std::unique_ptr<std::atomic<uint64_t>[]> resident;
    size_t pages = 0;

    explicit OfflineImage(size_t nodes) {
        std::array<size_t, 3> lengths{};
        for (unsigned i = 0; i < 3; ++i) {
            const auto key = "OFF_PATH" + std::to_string(i);
            auto &fd = stripe[i].fd;
            fd = ::open(required_path(key.c_str()), O_RDONLY | O_DIRECT | O_CLOEXEC);
            struct stat st{};
            if (fd < 0 || fstat(fd, &st) || st.st_size % 4096)
                throw std::runtime_error("Invalid stripe " + key);
            lengths[i] = st.st_size / 4096;
            pages += lengths[i];
        }
        if (!pages || pages > (1u << 28)) throw std::invalid_argument("Invalid image page count");
        for (unsigned i = 0; i < 3; ++i)
            if (lengths[i] != (pages + 2 - i) / 3) throw std::invalid_argument("Inconsistent image stripes");
        load_array("OFF_ROOT", roots);
        load_array("OFF_EXTRA", fallback);
        load_array("OFF_OFFSETS", offsets);
        load_array("OFF_REFS", refs);
        if (roots.size() != nodes || offsets.size() != nodes+1 || offsets.front() ||
            offsets.back() != refs.size() || !std::is_sorted(offsets.begin(), offsets.end()) ||
            std::any_of(refs.begin(), refs.end(), [this](auto pos){ return pos >= pages; }))
            throw std::invalid_argument("Invalid image directory");
        auto valid = [this](uint32_t ref){ return (ref >> 4) < pages && (ref & 15) < 15; };
        for (auto ref : roots)
            if (ref != UINT32_MAX && !valid(ref)) throw std::invalid_argument("Invalid root reference");
        for (auto &e : fallback)
            if (e.node >= nodes || e.parent >= nodes || !valid(e.ref))
                throw std::invalid_argument("Invalid fallback reference");
        const auto words = (pages + 63) / 64;
        resident.reset(new std::atomic<uint64_t>[words]);
        for (size_t i=0; i<words; ++i) resident[i].store(0, std::memory_order_relaxed);
        std::cout << "static_roots=" << nodes << " secondary=" << fallback.size()
                  << " static_ref_count=" << refs.size() << std::endl;
    }
    bool live(uint32_t pos) const {
        return (resident[pos / 64].load(std::memory_order_relaxed) >> (pos % 64)) & 1;
    }
    void mark(uint32_t pos, bool set) {
        const auto bit = uint64_t(1) << (pos % 64);
        if (set) resident[pos / 64].fetch_or(bit, std::memory_order_relaxed);
        else resident[pos / 64].fetch_and(~bit, std::memory_order_relaxed);
    }
    uint32_t demand(uint32_t id, uint32_t parent) const {
        const auto ref = roots[id];
        if (ref != UINT32_MAX || parent == UINT32_MAX) return ref;
        auto it = std::lower_bound(fallback.begin(), fallback.end(), std::make_pair(id, parent),
            [](const Tail &a, const auto &b){ return std::make_pair(a.node, a.parent) < b; });
        return it != fallback.end() && it->node == id && it->parent == parent ? it->ref : UINT32_MAX;
    }
};

// Only the consumer updates the per-parent coverage bitmap. Each bit is
// the child's slot in that parent's original, unfiltered adjacency list.
struct Expansion { uint32_t seed, child, slot; };
class EdgeLog {
    struct Edge { uint32_t seed, child; };
    static_assert(sizeof(Edge) == 8);
    std::vector<uint64_t> mask;
    std::deque<std::vector<Expansion>> pending;
    std::condition_variable cv;
    std::mutex mu;
    std::thread consumer;
    bool done = false;
    std::exception_ptr failure;
    int fd = -1;
    size_t queries = 0, events = 0, added = 0, high = 0;
    std::vector<Edge> buffer;

    void flush() {
        size_t n = buffer.size() * sizeof(Edge);
        auto p = reinterpret_cast<const char *>(buffer.data());
        while (n) {
            auto written = ::write(fd, p, n);
            if (written < 0 && errno == EINTR) continue;
            if (written <= 0) throw std::runtime_error("Edge log write failed");
            p += written;
            n -= written;
        }
        buffer.clear();
    }
    void consume(void (*pin)()) {
        try {
            if (pin) pin();
            for (;;) {
                std::vector<Expansion> batch;
                {
                    std::unique_lock lock(mu);
                    cv.wait(lock, [&]{ return done || !pending.empty(); });
                    if (pending.empty()) break;
                    batch = std::move(pending.front());
                    pending.pop_front();
                }
                cv.notify_all();
                ++queries;
                for (auto edge : batch) {
                    if (edge.slot >= 64 || edge.child >= mask.size()) throw std::logic_error("Invalid expansion");
                    ++events;
                    auto &word = mask.at(edge.seed);
                    const auto bit = uint64_t(1) << edge.slot;
                    if (word & bit) continue;
                    word |= bit;
                    ++added;
                    buffer.push_back({edge.seed, edge.child});
                    if (buffer.size() == 32768) flush();
                }
            }
            flush();
            if (::fdatasync(fd)) throw std::runtime_error("Edge log sync failed");
        } catch (...) {
            std::lock_guard lock(mu);
            failure = std::current_exception();
            done = true;
            cv.notify_all();
        }
    }
  public:
    EdgeLog(size_t nodes, void (*pin)()) {
        load_array("ONLINE_MASK", mask);
        if (mask.size() != nodes) throw std::invalid_argument("Coverage size mismatch");
        buffer.reserve(32768);
        fd = ::open(required_path("ONLINE_LOG"), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
        if (fd < 0) throw std::runtime_error("Cannot create fresh edge log");
        try { consumer = std::thread([this, pin]{ consume(pin); }); }
        catch (...) { ::close(fd); throw; }
    }
    void push(std::vector<Expansion> &&batch) {
        std::unique_lock lock(mu);
        cv.wait(lock, [&]{ return done || pending.size() < 64; });
        if (failure) std::rethrow_exception(failure);
        if (done) throw std::logic_error("Edge log already closed");
        pending.emplace_back(std::move(batch));
        high = std::max(high, pending.size());
        lock.unlock();
        cv.notify_one();
    }
    void finish() {
        if (!consumer.joinable()) return;
        { std::lock_guard lock(mu); done = true; }
        cv.notify_all();
        consumer.join();
        int rc = ::close(fd);
        if (failure) std::rethrow_exception(failure);
        if (rc) throw std::runtime_error("Edge log close failed");
        std::cout << "online queries=" << queries << " events=" << events
                  << " new_edges=" << added << " backlog=" << high << std::endl;
    }
    ~EdgeLog() {
        try { finish(); }
        catch (const std::exception &e) { std::cerr << e.what() << std::endl; }
    }
};
}
