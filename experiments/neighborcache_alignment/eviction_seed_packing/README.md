# Eviction-triggered DiskANN NeighborCache

> Historical experiment. Use [commit 5a57803](https://github.com/strivesnail/Merit/tree/5a57803866fd11aaf5f46adfa92637912f8f67f1)
> for the commands and measurements below. The current preparation script
> uses this layer as a dependency of the single NC search profile.


This directory packages the L=32 benchmark implementation. A query records expanded parent–child pairs starting at depth three (medoid at depth zero). An N-cache eviction freezes subscribed seed fragments. If a required member is already absent, its fragment can be sent directly to packing. Fragments from one query go to the same one of 256 open-page positions. Pages seal when full or when the next fragment does not fit. Background writers persist the sealed 4 KiB pages.

The retained implementation includes stable seed records, compact page and slot references, a 64-shard slot-based N-cache LRU and shared prefetch entries whose storage is reused on replacement. The benchmark archives scalar query statistics in losslessly compressed windows and reconstructs the per-query CSV and percentiles after search.

The [dynamic-quota variant](dynamic_quota/README.md) adds role-separated packing, bounded replacement and optional cross-page deduplication.

## Build on Linux

From the repository root, prepare a separate source tree and compile the benchmark driver. This uses the DiskANN dependencies listed in the root README plus GNU patch, Boost with `unordered_flat_map` (tested with 1.85), and the zstd development library.

```sh
python3 experiments/neighborcache_alignment/eviction_seed_packing/prepare.py build/eviction-source
cmake -S build/eviction-source -B build/eviction -DCMAKE_BUILD_TYPE=Release
cmake --build build/eviction --target search_disk_index -j
build/eviction/apps/search_disk_index --help
```

For dependencies in a separate prefix, CMake accepts `CMAKE_PREFIX_PATH`, `MKL_PATH`, `MKL_INCLUDE_PATH` and `OMP_PATH`. The prepared tree contains the benchmark's search loop, Linux graph reader and cache headers. The main DiskANN search and shared backend have their own build instructions in the root README.

For cached search, set `NEIGHBORCACHE_NCACHE_CAP_NODES=765308`, `NEIGHBORCACHE_SHARED_PAGE_CACHE_PAGES=3200`, and `NEIGHBORCACHE_DCACHE_WRITER_THREADS=4`. Pass `--data_type int8 --dist_fn l2 --search_list 32 --beamwidth 8 --num_threads 10 --recall_at 10 --num_nodes_to_cache 0 --enable_query_sector_cache true` with your index prefix, query file, ground truth (or `null`), and a fresh result prefix. Use a separate working directory per run for the window counters. For the two-SSD layout, `MERIT_GRAPH_LOGICAL`, `MERIT_GRAPH_EVEN` and `MERIT_GRAPH_ODD` select the logical graph and its even/odd backing files. `MERIT_D_ODD` sets the alternate D-page file. For performance runs, record successful pre-run TRIM on both backing SSDs as described in the repository experiment instructions.

## L=32 measurement

The trace contains 500,000 distinct 100-dimensional int8 SPACEV queries, repeated ten times and shuffled. The input trace SHA-256 is `a1ca9d95c82dba62083d6785cb9517e1b7b456a1166345504cf26c2b5c4b54f1`. The run used L2, top 10, beam width 8, 10 query threads, 4 writers, 765,308 N-cache nodes and 3,200 shared prefetch pages. The cache stayed live across ten 500,000-query windows. The graph and D pages were split by page parity across two SSDs; each D file had 16 GiB preallocated. Each timed run started after successful TRIM on both SSDs.

| Implementation | QPS | Peak RSS (GiB) | Prefetch read hit | Seed write hit |
|---|---:|---:|---:|---:|
| Compact seed directory before this series | 14,584.89 | 7.955 | 33.956% | 22.423% |
| Retained configuration | 14,839.59 | 5.606 | 33.977% | 22.423% |

QPS covers the query loop. Peak RSS includes the index, trace, caches and benchmark statistics. Prefetch read hit is the share of node lookups served by resident prefetch, with forwarded dirty reads excluded. Seed write hit is the share of eviction-triggered insertions into an open page for which the seed already has a resident prefetch or readable D-page entry. The union counts each insertion once. End-of-run drain and direct insertions have separate counters.

Each variant was measured once. All 5M top-10 result IDs and distances matched across configurations. [All variants](l32-results.csv) · [Retained configuration by window](l32-write-hit-windows.csv).
