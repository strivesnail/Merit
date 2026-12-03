# DiskANN + NeighborCache with M-cache and heat heaps

This branch runs the optimized DiskANN N-cache and shared prefetch with a bounded, heat-managed D-cache. M-cache counts node expansions and traversed edges. A maximum heap nominates a seed for admission. When D-cache fills, a strictly hotter seed can replace the minimum-heat resident. SSD slots are reused after outstanding reads and writes complete.

## Build the heap variant

```sh
python3 experiments/neighborcache_alignment/diskann_mcache_heap/prepare.py build/heap-source
cmake -S build/heap-source -B build/heap -DCMAKE_BUILD_TYPE=Release
cmake --build build/heap --target search_disk_index -j
```

Set `NEIGHBORCACHE_NCACHE_CAP_NODES` to a positive node count and use a fresh DiskANN result prefix. The search binary prints `heat_policy` with the active D capacity, M capacity, edge threshold and heap shard count.

[Heap implementation and settings](experiments/neighborcache_alignment/diskann_mcache_heap/README.md) · [DiskANN dependencies](diskann/README.md) · [Experiment ledger](experiments/neighborcache_alignment/EXPERIMENTS.md) · [Optimized eviction-triggered baseline on main](https://github.com/strivesnail/Merit/tree/main/experiments/neighborcache_alignment/eviction_seed_packing)
