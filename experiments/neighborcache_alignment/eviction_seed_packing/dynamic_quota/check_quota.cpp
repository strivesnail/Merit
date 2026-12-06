#include "prefetch_quota_lru.h"
#include <cassert>

using Policy = diskann::PrefetchQuotaLru;

int main() {
    Policy cache(10, 2);
    auto leaf = cache.admit(0, Policy::Leaf);
    for (unsigned i = 1; i < 9; ++i) cache.admit(i, Policy::Internal);
    for (unsigned i = 0; i < 17; ++i) {
        cache.hit(leaf, true);
        cache.query_finished();
    }
    assert(!cache.stats().monitoring && cache.stats().leaf_tenths == 0 && cache.history().empty());
    cache.admit(9, Policy::Internal);
    assert(cache.stats().monitoring && cache.stats().leaf_tenths == 1);
    cache.hit(leaf, true);
    cache.query_finished();
    cache.query_finished();
    auto first = cache.history().at(0);
    assert(first.start == 17 && first.end == 19 && first.hits[0] == 1 && first.new_leaf_tenths == 2);
    assert(!cache.stats().monitoring);
    cache.hit(leaf, true);
    cache.query_finished();
    cache.admit(10, Policy::Leaf);
    assert(cache.stats().monitoring && cache.stats().resident[0] == 2);
    cache.query_finished();
    cache.query_finished();
    auto second = cache.history().at(1);
    assert(second.start == 20 && second.end == 22 && second.hits[0] == 0);
    for (unsigned leaves : {0u, 35u, 36u, 100u}) {
        Policy rounded(100, 2);
        for (unsigned i = 0; i < 100; ++i)
            rounded.admit(i, i < leaves ? Policy::Leaf : Policy::Internal);
        unsigned expected = leaves == 0 ? 1 : leaves == 100 ? 9 : 4;
        assert(rounded.stats().monitoring && rounded.stats().leaf_tenths == expected);
        rounded.query_finished();
        rounded.query_finished();
        assert(rounded.history().at(0).start == 0 && rounded.history().at(0).end == 2);
    }
}
