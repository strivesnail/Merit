#include "seed_page_packer.h"
#include <cassert>
#include <random>
#include <set>
#include <vector>

struct Seed { std::vector<uint32_t> ids; };
using Page = std::vector<const Seed*>;
using Packed = std::pair<Page, unsigned>;

int main() {
    diskann::SeedPagePacker<const Seed*, 10> packer(10);
    Seed a{{0,1,2,3,4,5,6,7}}, b{{10,11,12}}, c{{13,14,15,16,17,18,19}};
    std::vector<Packed> output;
    auto emit = [&](const Page& page, unsigned n) { output.emplace_back(page, n); };

    packer.push(&a, 8, emit);
    assert(output.empty());
    packer.push(&b, 3, emit);
    assert((output == std::vector<Packed>{{{&a}, 8}}));
    packer.push(&c, 7, emit);
    assert((output.back() == Packed{{&b, &c}, 10}));
    assert(packer.empty());

    // Leave room for a seed that shares a node with the current page.
    Seed overlap{{7,20,21}};
    packer.push(&a, 8, emit);
    packer.push(&overlap, 3, emit);
    assert((output.back() == Packed{{&a, &overlap}, 10}));
    packer.push(&b, 3, emit);
    packer.finish(emit);
    assert((output.back() == Packed{{&b}, 3}));
    packer.finish(emit);
    assert(output.size() == 4);

    // One arrival can detach two independent lists before either is consumed.
    Seed full{{30,31,32,33,34,35,36,37,38,39}};
    std::array<Page,2> detached;
    unsigned emitted=0;
    auto detach=[&](Page& page,unsigned) { detached.at(emitted++).swap(page); };
    packer.push(&a,8,detach);
    packer.push(&full,10,detach);
    packer.push(&b,3,detach);
    assert(emitted==2 && detached[0]==Page{&a} && detached[1]==Page{&full});
    packer.finish(emit);
    assert((output.back()==Packed{{&b},3}));

    std::mt19937 rng(12345);
    for (unsigned trial = 0; trial < 15; ++trial) {
        diskann::SeedPagePacker<const Seed*, 10> test(10);
        std::vector<Seed> seeds(400);
        std::vector<Packed> expected, actual;
        Page open;
        std::set<uint32_t> ids;
        auto close = [&] {
            expected.emplace_back(open, ids.size());
            open.clear();
            ids.clear();
        };
        auto record = [&](const Page& page, unsigned n) { actual.emplace_back(page, n); };
        for (auto& seed : seeds) {
            unsigned n = 2 + rng() % 9;
            std::set<uint32_t> members;
            while (members.size() < n) members.insert(rng() % 40);
            seed.ids.assign(members.begin(), members.end());
            auto merged = ids;
            merged.insert(members.begin(), members.end());
            if (merged.size() > 10) close();
            ids.insert(members.begin(), members.end());
            open.push_back(&seed);
            if (ids.size() == 10) close();
            test.push(&seed, n, record);
            assert(expected == actual);
        }
        if (!open.empty()) close();
        test.finish(record);
        assert(expected == actual && test.empty());
    }
}
