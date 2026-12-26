# Dynamic D-cache quotas and parent-copy deduplication

> Historical experiment. Use [commit 5a57803](https://github.com/strivesnail/Merit/tree/5a57803866fd11aaf5f46adfa92637912f8f67f1)
> for the commands and measurements below. The current preparation script
> uses this layer as a dependency of the single NC search profile.


For navigation and the default PipeANN scheduler, use the [main search example](../../../../README.md#search). The historical measurements below used the medoid and the full N-cache budget.

Prepare the measured DiskANN driver from the repository root.

```sh
python3 experiments/neighborcache_alignment/eviction_seed_packing/prepare.py --dynamic-quota build/quota-source
cmake -S build/quota-source -B build/quota -DCMAKE_BUILD_TYPE=Release
cmake --build build/quota --target search_disk_index -j
```

The in-memory regression checks exercise same-query packing, duplicate slots, first-fill rounding and the pause between monitoring windows. From the repository root:

```sh
checks=experiments/neighborcache_alignment/eviction_seed_packing/dynamic_quota
for test in check_packing check_quota; do
    c++ -std=c++17 -pthread -Ibuild/quota-source/include "$checks/$test.cpp" -o "build/$test" && "build/$test" || exit 1
done
```

Use the [search arguments and dependencies](../README.md#build-on-linux) with the new executable. The SPACEV100M L=32 run used these cache settings.

```sh
export NEIGHBORCACHE_NCACHE_CAP_NODES=765308
export NEIGHBORCACHE_SHARED_PAGE_CACHE_PAGES=3200
export NEIGHBORCACHE_DCACHE_WRITER_THREADS=4
export NEIGHBORCACHE_ROLE_DCACHE_PAGES=1818182
export MERIT_TRY_PARENT_DEDUP=1
```

The role capacity counts 4 KiB D-cache pages across both drives. A packing group keeps two open pages per role and favors fragments from the same query. Each of 64 replacement shards maintains a leaf LRU and an internal LRU. At first fill, the policy rounds the observed leaf share to tenths and clamps it to 10–90%. Subsequent 500K-query monitoring windows compare prefetch hits per resident page. The winning role gains one tenth of capacity. When targets change, monitoring resumes once occupancy reaches them.

When adding children to a parent seed, the packer retains the first child. For each later child, it can omit the new copy if the query found the child's own page, that page is still resident in D-cache at the admission check, and the edge-history bitmap has no record of a previous hit through the parent. A hash collision favors retaining the copy. Previously stored copies stay in place. Unset `MERIT_TRY_PARENT_DEDUP` for the control run. The instrumentation uses an 8 MiB history bitmap and samples edges in both modes.

## SPACEV100M results

500K distinct queries repeated ten times, L=32, W=8, ten query threads, four writers, two preallocated D-cache files on SSDs 0 and 1. Both runs started cold after TRIM. The full-run comparison uses one historical control and one deduplication run. All 5M top-10 ID and distance results matched.

| Metric | Dynamic quota | Dynamic quota with deduplication |
|---|---:|---:|
| Background page writes | 19,128,188 | 17,119,221 |
| Prefetch hit rate | 21.31% | 21.60% |
| Total reads per query | 33.8720 | 33.7448 |
| QPS | 8,601.50 | 8,766.63 |

A separate 2M-query comparison measured resident duplicate slots directly. Both caches held 1,818,182 pages. Duplicate slots fell from 5,482,462 to 5,265,016 and distinct resident nodes increased from 11,845,205 to 12,119,462.
