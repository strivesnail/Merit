#include <immintrin.h>
#include <cassert>
#include <iostream>
#include <unordered_set>
#include "fusion.h"
#include "query_visited.h"
#include "neighbor.h"
#include "fused_pq.h"
#include "inline_rerank.h"
#include <random>

// Cover both the four-candidate loop and each possible remainder.
static void check_pq() {
    std::mt19937 gen(144);
    uint8_t codes[512 * 40], scratch[512 * 40];
    uint32_t ids[512];
    float table[40 * 256], out[512];
    for (auto &x : codes) x = uint8_t(gen());
    for (auto &x : ids) x = gen() % 512;
    for (auto &x : table) x = float(gen() % 100000) * .013f;
    for (size_t n = 0; n <= 512; ++n) {
        diskann::fusion::score40<4>(ids, n, codes, table, scratch, out);
        for (size_t i = 0; i < n; ++i) {
            float sum = 0;
            for (size_t j = 0; j < 40; ++j)
                sum += table[256 * j + codes[40 * ids[i] + j]];
            assert(out[i] == sum);
        }
    }
}

static void check_lookahead() {
    using namespace diskann::fusion;
    std::mt19937 gen(531);
    Handled handled;
    std::unordered_set<uint32_t> expected;
    for (unsigned i=0; i<25000; ++i) {
        const auto id = i == 0 ? UINT32_MAX : gen() % 32000;
        assert(handled.contains(id) == bool(expected.count(id)));
        handled.push_back(id);
        handled.push_back(id);
        expected.insert(id);
    }
    for (auto id : expected) assert(handled.contains(id));
    // Include partial SIMD blocks and ties at the queue tail.
    for (unsigned n=1; n<=16; ++n) {
        for (unsigned trial=0; trial<500; ++trial) {
            float distances[16];
            unsigned mask=0;
            for (unsigned i=0; i<n; ++i) {
                distances[i] = float(gen() % 9);
                if (distances[i] <= 4.f) mask |= 1u << i;
            }
            assert(candidate_mask(distances, n, 4.f) == mask);
        }
    }
}

static void check_dense_page() {
    using namespace diskann::rank_page;
    alignas(4) char page[block]{}, staging[15][width]{}, vector[100]{};
    const char *members[15];
    for (unsigned i = 0; i < slots(); ++i) {
        members[i] = staging[i];
        put(staging[i], 64);
        for (unsigned j = 0; j < 64; ++j)
            put(staging[i] + 4 + 4 * j, (1u << 27) - 1 - j - 64 * i);
        vector[0] = char(i);
        attach(staging[i], vector, 100);
        put(staging[i], (header(staging[i]) & ~0xff00u) |
            (score(i == 14, 0, 0) << 8));
    }
    seal(page, 15, 1, members, 100);
    for (unsigned i = 0; i < slots(); ++i) {
        const char *record = at(page, i);
        uint32_t tmp[65];
        const auto decoded = list(const_cast<char *>(record), tmp);
        assert(decoded[0] == 64);
        for (unsigned j = 0; j < 64; ++j)
            assert(decoded[1 + j] == (1u << 27) - 1 - j - 64 * i);
        if (has(record)) assert(coords(record)[0] == char(i));
    }
    assert(has(at(page, 14)) && !has(at(page, 13)));
}

static void check_visited() {
    using diskann::fusion::QueryVisited;
    unsetenv("MERIT_FAST_VISITED");
    assert(!QueryVisited().accelerated());
    for (bool enabled : {false, true}) {
        setenv("MERIT_FAST_VISITED", enabled ? "1" : "0", 1);
        QueryVisited visited;
        assert(visited.accelerated() == (enabled && QueryVisited::supported()));
        std::unordered_set<uint32_t> reference;
        auto check = [&](uint32_t id) {
            const bool expected = reference.insert(id).second;
            assert(visited.insert(id).second == expected);
        };
        for (int pass = 0; pass < 2; ++pass) {
            // UINT32_MAX also represents an unoccupied slot.
            check(UINT32_MAX);
            check(UINT32_MAX);
            check(0);
            check(0);
            // Force overflow by putting more than 16 distinct IDs in bucket 0.
            for (uint32_t id = 1, count = 0; count < 48; ++id) {
                if ((id * 2654435769u) >> 18) continue;
                check(id);
                check(id);
                ++count;
            }
            std::mt19937 gen(491);
            for (unsigned i = 0; i < 400000; ++i) {
                const uint32_t id = gen() % 100000000;
                check(id);
                check(id);
            }
            for (auto id : reference)
                assert(!visited.insert(id).second);
            visited.clear();
            visited.clear();
            reference.clear();
        }
        uint32_t children[] = {7, 2, 7, UINT32_MAX, 3, 2}, out[6];
        visited.prefetch(children, 6);
        assert(diskann::fusion::collect(children, 6, out, visited) == 4);
        assert(out[0] == 7 && out[1] == 2 && out[2] == UINT32_MAX && out[3] == 3);
        assert(!visited.insert(7).second);
        std::cout << "visited set passed, AVX-512 active=" << visited.accelerated() << '\n';
    }
    unsetenv("MERIT_FAST_VISITED");
}

int main() {
    check_visited();
    check_lookahead();
    check_pq();
    check_dense_page();
    using namespace diskann;
    NeighborPriorityQueue q(7);
    for(unsigned i=0;i<7;++i) {
        Neighbor n(i,100.0f+i);
        n.nc_parent=42;
        q.insert(n);
    }
    unsigned probes=0;
    auto ignore=[&](size_t){++probes;return false;};
    assert(!fusion::try_near(q,100.f,ignore)&&probes==3);
    q.mark_expanded(1);
    q.mark_expanded(2);
    q.mark_expanded(3);
    // Entries at 105 are eligible, 106 never is, and the head is left alone.
    probes=0;
    assert(!fusion::try_near(q,100.f,ignore)&&probes==2);
    assert(fusion::try_near(q,100.f,[&](size_t i){
        if (q[i].distance!=105.f)return false;
        q.mark_expanded(q[i].id);
        return true;
    }));
    assert(q.closest_unexpanded().id==0);
    assert(q.closest_unexpanded().id==4);
    assert(q.closest_unexpanded().id==6);
    assert(!q.has_unexpanded_node());
    fusion::Handled handled;
    handled.push_back(53);
    uint32_t children[]={51,52,53,54};
    float scores[]={1.f,2.f,3.f,4.f};
    assert(!fusion::rejected(51,children,scores,4,2.f,handled));
    assert(!fusion::rejected(52,children,scores,4,2.f,handled));
    assert(!fusion::rejected(53,children,scores,4,2.f,handled));
    assert(fusion::rejected(54,children,scores,4,2.f,handled));
    assert(!fusion::rejected(55,children,scores,4,2.f,handled));
    std::unordered_set<uint32_t> seen={51,53};
    uint32_t ids[]={51,60,53,60,61},out[5];
    assert(fusion::collect(ids,5,out,seen)==2&&out[0]==60&&out[1]==61);
    assert(fusion::collect(ids,5,out,seen)==0);
    unsetenv("MERIT_NEAR_PREFETCH");
    assert(!fusion::option("MERIT_NEAR_PREFETCH","replace"));
    unsetenv("MERIT_PQ_LOOKAHEAD");
    assert(!fusion::option("MERIT_PQ_LOOKAHEAD","all"));
    std::cout<<"priority, tolerance, capacity, bridge exclusion, deduplication and defaults passed\n";
}
