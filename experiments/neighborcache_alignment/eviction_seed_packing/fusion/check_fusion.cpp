#include <immintrin.h>
#include <cassert>
#include <iostream>
#include <unordered_set>
#include "fusion.h"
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

static void check_dense_page() {
    using namespace diskann::rank_page;
    setenv("MERIT_LAYOUT", "dense", 1);
    setenv("MERIT_SELECT", "internal", 1);
    setenv("MERIT_SLOTS", "15", 1);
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
            (config().score(i, i < 14, 0, 0, 0, false) << 8));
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

int main() {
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
    std::vector<uint32_t> handled={53};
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
