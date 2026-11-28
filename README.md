# PipeANN + NeighborCache

This branch integrates PipeANN's asynchronous search with the MERIT cache. PipeANN loads the shared backend at runtime. The backend builds against the DiskANN cache headers in this checkout. The native DiskANN release is on [main](https://github.com/strivesnail/Merit/tree/main).

- The node cache uses 64 LRU shards and a counting Bloom filter.
- Starting at depth three (the medoid is depth zero), an expanded parent and its expanded children form a seed group. Up to three consecutive new groups can share one physical page when their distinct records fit. Later queries can add children to an existing seed.
- A node-cache miss probes the node's own seed and the discovery parent's seed. Resident page images are shared across workers. Demand reads fetch a D page or fall back to the original index. Four background workers write new and updated pages by default.

## Build on Linux

```sh
cmake -S neighborcache_backend -B neighborcache_backend/build -DCMAKE_BUILD_TYPE=Release
cmake --build neighborcache_backend/build -j
ctest --test-dir neighborcache_backend/build --output-on-failure
cmake -S pipeann -B pipeann/build -DCMAKE_BUILD_TYPE=Release -DIO_ENGINE=aio -DUSE_TCMALLOC=OFF
cmake --build pipeann/build -j --target search_disk_index
export PIPEANN_NMD=1
export NEIGHBORCACHE_BACKEND_LIBRARY="$PWD/neighborcache_backend/build/libneighborcache_backend.so"
```

Use a fresh `PIPEANN_NMD_PATH` for each independent run. Set `NEIGHBORCACHE_NCACHE_CAP_NODES` and `NEIGHBORCACHE_SHARED_PAGE_CACHE_PAGES` to the node and prefetch capacities for that run.

See the [PipeANN dependencies](pipeann/README.md), [cache configuration](diskann/README-path-seed.md), [engine integration](neighborcache_backend/README.md), [dual-SSD benchmark](experiments/spacev100m_dual/README.md) and [experiment ledger](experiments/neighborcache_alignment/EXPERIMENTS.md).
