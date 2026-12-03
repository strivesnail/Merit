# DiskANN with M-cache and heat heaps

This variant starts from the optimized DiskANN node cache, 64-shard shared prefetch, batched search reads and background writers on main. Each completed query contributes one unit of node heat per expansion and one unit of edge heat per observed discovery-parent/expanded-child pair. The M table and heat decay are from commit `2b31236`. Its 64 shards evict nonresident metadata by LRU and protect metadata for resident D seeds.

The maximum heap ranks candidates that are present in N-cache and have at least one significant edge. The minimum heap ranks resident D seeds. Both use four shards and rank by node heat, breaking ties by M slot in the historical direction. With space available, the hottest candidate gets a page. Once full, a candidate must be strictly hotter than the coldest resident. One 4 KiB page contains the chosen seed and its highest-heat children, up to ten records in total (fewer for wider records). Edge heat of two is significant by default.

Queries update heat at completion. At most one builder assembles an admission, replacement or membership refresh at a time. It uses query records, then a non-promoting N-cache lookup, then base-index reads when necessary. Other queries can update heat during assembly. The builder rechecks the selection before publishing it. Search checks the node cache, then the node's and parent's seed pages in shared prefetch or on SSD. A reader holds a reference to that generation until its read completes. Only an idle, fully written slot can be reused. Prefetch keys include the generation. Busy replacements are reconsidered on later queries.

## Build and run

From a Git checkout, use the prepared source for this branch's heap implementation. Preparation applies the same optimized DiskANN sources as the eviction-triggered benchmark, followed by the heap integration. Linux dependencies include libaio, Boost with unordered_flat_map, zstd, OpenMP and the usual DiskANN dependencies.

```sh
python3 experiments/neighborcache_alignment/diskann_mcache_heap/prepare.py build/heap-source
cmake -S build/heap-source -B build/heap -DCMAKE_BUILD_TYPE=Release
cmake --build build/heap -j --target search_disk_index
```

Use the ordinary DiskANN search arguments and a fresh result prefix. Positive `NEIGHBORCACHE_NCACHE_CAP_NODES` enables NC. The driver prints `heat_policy` at startup and `heap_cache` after draining.

| Setting | Unit | Default |
|---|---|---:|
| NEIGHBORCACHE_DCACHE_CAP | physical 4 KiB pages across the D stripes | 65,536 |
| NEIGHBORCACHE_MCACHE_CAP | metadata records | twice D capacity |
| NEIGHBORCACHE_SEED_T | minimum edge heat | 2 |
| NEIGHBORCACHE_SHARED_PAGE_CACHE_PAGES | shared RAM pages | 3,200 |
| NEIGHBORCACHE_DCACHE_WRITER_THREADS | writers | 4 |

M capacity must exceed D capacity to leave room for candidates. D capacity counts occupied slots independently of the number of rewrites. `heap_cache` reports inserts, replacements, membership refreshes, writes and additional base reads for assembly. The per-query search-read statistics cover foreground demand. Set `MERIT_CHECK_NCACHE_RECIPES=1` for an end-of-run disk readback of every live slot and a write-accounting check. For striped runs, provide the graph stripe settings and a fresh `MERIT_D_ODD` file, and TRIM both participating SSDs before timing.

## Correctness check

```sh
cmake --build build/heap --target check_heap_policy
build/heap/apps/check_heap_policy "/dev/shm/merit-heap-check-$$.page"
```

The single-slot check covers the edge threshold, equal scores, an outstanding reader and replacement of a released slot. A separate SPACEV100M pressure run replayed 3,000 real queries twice at L=32, W=8 with ten search workers on two trimmed SSDs. All 6,000 top-10 ID and distance rows matched the saved reference byte for byte. With a 128-page D limit, the run inserted 128 seeds, replaced 14 and refreshed 475 pages. The final readback verified all 128 slots. The two stripes occupied 256 KiB each.
