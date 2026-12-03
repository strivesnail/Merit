// Run against a prepared tree. Pass a fresh page-file path on tmpfs.
#include "neighborcache_path_seed.h"
#include <cassert>
#include <chrono>
#include <filesystem>

int main(int argc, char** argv) {
    using namespace diskann;
    assert(argc == 2);
    const auto path = std::filesystem::path(argv[1]);
    if (std::filesystem::exists(path)) throw std::runtime_error("page file already exists");
    setenv("NEIGHBORCACHE_DCACHE_CAP", "1", 1);
    setenv("NEIGHBORCACHE_MCACHE_CAP", "4096", 1);
    setenv("NEIGHBORCACHE_SEED_T", "2", 1);
    setenv("NEIGHBORCACHE_DCACHE_WRITER_THREADS", "1", 1);
    setenv("MERIT_CHECK_NCACHE_RECIPES", "1", 1);
    unsetenv("MERIT_D_ODD");
    NeighborCacheNodes nodes(512, 16);
    PathSeedCache pages(path.string(), 16, 64, []{});
    pages.set_node_cache(&nodes, 4);
    auto observe = [&](uint32_t seed, uint32_t child) {
        PathSeedCache::Query query;
        for (auto id : {seed, child}) {
            query.add(id, id == seed ? UINT32_MAX : seed, reinterpret_cast<char*>(&id), 4, nullptr, 0, 16);
            auto watchers = nodes.admit(id, query.records.back().data.data());
            assert(watchers.empty());
        }
        pages.commit(query, 0, [](uint32_t, char*) { throw std::logic_error("unexpected base read"); });
    };
    auto wait_for_write = [&](uint64_t count) {
        auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
        while (pages.write_count() < count) {
            if (std::chrono::steady_clock::now() > deadline) throw std::runtime_error("write timed out");
            std::this_thread::yield();
        }
    };
    observe(10, 11);
    assert(pages.page_count() == 0);  // first edge observation is below threshold
    observe(10, 11);
    wait_for_write(1);
    observe(20, 21);
    observe(20, 21);                 // equal heat cannot displace the resident
    assert(!pages.lookup(20, UINT32_MAX, 0).p);
    auto held = pages.lookup(11, 10, 0);
    assert(held.p && held.image.bytes);
    observe(20, 21);                 // hotter, but reader still holds old generation
    assert(!pages.lookup(20, UINT32_MAX, 0).p);
    uint32_t value = 0;
    std::memcpy(&value, pages.record(held), sizeof(value));
    assert(value == 11);
    held = {};
    observe(20, 21);                 // reuse the single SSD slot
    wait_for_write(2);
    assert(!pages.lookup(11, 10, 0).p);
    auto next = pages.lookup(21, 20, 0);
    std::memcpy(&value, pages.record(next), sizeof(value));
    assert(value == 21 && pages.page_count() == 1);
    pages.drain_at_end();
    assert(std::filesystem::file_size(path) == 4096);
    std::filesystem::remove(path);
}
