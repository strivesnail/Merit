# DiskANN + NeighborCache

This branch contains the native DiskANN integration of MERIT. The cache builds 4 KiB pages from the nodes actually expanded by a query. The PipeANN integration has its own [pipeann-nmd branch](https://github.com/strivesnail/Merit/tree/pipeann-nmd).

- The node cache uses 64 LRU shards and a counting Bloom filter.
- Starting at depth three (the medoid is depth zero), an expanded parent and its expanded children form a seed group. Up to three consecutive new groups can share one physical page when their distinct records fit. Later queries can add children to an existing seed.
- A node-cache miss probes the node's own seed and the discovery parent's seed. Resident page images are shared across workers. Demand reads fetch a D page or fall back to the original index. Four background workers write new and updated pages by default.

For the bounded D-cache with dynamic leaf/internal quotas and selective parent-copy deduplication, use the [dynamic-quota build and configuration](experiments/neighborcache_alignment/eviction_seed_packing/dynamic_quota/README.md).

## In-memory navigation graph

Both native DiskANN and the dynamic-quota build support the Starling/MARGO navigation graph format. Add
`--mem_index_path path/to/nav --mem_L 8` to `search_disk_index`. For an unfiltered query, DiskANN searches
the sampled graph in RAM, takes up to `min(mem_L, L)` tagged disk node IDs, scores them with the disk index's PQ
table and uses them to start the usual beam search. Each starting node is a root for path-seed learning.
`--mem_L 0` (default) selects the usual medoid. Filtered queries use the label-specific medoid.

The prefix names three files: `nav` (static Vamana graph), `nav.data` (vectors), and `nav.tags`
(one uint32 disk node ID per sample, in sample order). Use the disk index's data type, original vector
dimensions and metric. Tags must match the node numbering of the disk layout used for search.
The graph uses additional RAM; account for it separately when choosing an N-cache budget.

To create a graph with this checkout's tools, the following example samples 1% of a float L2 dataset.
Use a new output prefix. The static memory builder preserves sample row order.

```sh
cmake --build diskann/build --target gen_random_slice build_memory_index -j
diskann/build/apps/utils/gen_random_slice float base.bin sample 0.01
diskann/build/apps/build_memory_index --data_type float --dist_fn l2 \
    --data_path sample_data.bin --index_path_prefix nav -R 48 -L 128
cp sample_ids.bin nav.tags
```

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
