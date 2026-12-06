# DiskANN + NeighborCache

This branch contains the native DiskANN integration of MERIT. The cache builds 4 KiB pages from the nodes actually expanded by a query. The PipeANN integration has its own [pipeann-nmd branch](https://github.com/strivesnail/Merit/tree/pipeann-nmd).

- The node cache uses 64 LRU shards and a counting Bloom filter.
- Starting at depth three (the medoid is depth zero), an expanded parent and its expanded children form a seed group. Up to three consecutive new groups can share one physical page when their distinct records fit. Later queries can add children to an existing seed.
- A node-cache miss probes the node's own seed and the discovery parent's seed. Resident page images are shared across workers. Demand reads fetch a D page or fall back to the original index. Four background workers write new and updated pages by default.

For the bounded D-cache with dynamic leaf/internal quotas and selective parent-copy deduplication, use the [dynamic-quota build and configuration](experiments/neighborcache_alignment/eviction_seed_packing/dynamic_quota/README.md).

## Build on Linux

```sh
cmake -S diskann -B diskann/build -DCMAKE_BUILD_TYPE=Release
cmake --build diskann/build -j --target search_disk_index build_disk_index
cmake -S neighborcache_backend -B neighborcache_backend/build -DCMAKE_BUILD_TYPE=Release
cmake --build neighborcache_backend/build -j
ctest --test-dir neighborcache_backend/build --output-on-failure
```

DiskANN supports a baseline search with zero NC capacity. For a cached search, set `NEIGHBORCACHE_NCACHE_CAP_NODES` to a positive node count and use a fresh result prefix.

See the [DiskANN dependencies](diskann/README.md), [cache configuration](diskann/README-path-seed.md), [engine integration](neighborcache_backend/README.md), [dual-SSD benchmark](experiments/spacev100m_dual/README.md) and [experiment ledger](experiments/neighborcache_alignment/EXPERIMENTS.md).

The [eviction-triggered DiskANN cache experiment](experiments/neighborcache_alignment/eviction_seed_packing/README.md) includes the measured L=32 implementation, build instructions and 5M-query results.
