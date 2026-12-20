# MERIT + Nav + PipeANN

MERIT starts DiskANN search from a small tagged graph in RAM, caches expanded
nodes and groups related records into 4 KiB SSD pages. With navigation and
the path cache enabled, Linux searches use the PipeANN-style rolling AIO
scheduler by default. Each query thread submits reads, expands up to two
ready candidates in distance order and refills the available slots. It can
continue after one completion. The beam width bounds the number of active
candidates, including those already in memory.

## Build the bounded cache on Linux

The SPACEV100M configuration uses the [dynamic quota cache](experiments/neighborcache_alignment/eviction_seed_packing/dynamic_quota/README.md)
with separate leaf and internal LRUs. Start from a Git checkout with the
[DiskANN dependencies](diskann/README.md), libaio, zstd and GNU patch installed.
Choose a new source directory for each preparation.

```sh
python3 experiments/neighborcache_alignment/eviction_seed_packing/prepare.py \
    --dynamic-quota build/merit-source
cmake -S build/merit-source -B build/merit -DCMAKE_BUILD_TYPE=Release
cmake --build build/merit -j --target search_disk_index
```

## Search

Set the input prefixes and use a fresh writable output prefix. This example
uses 100-dimensional int8 SPACEV vectors and the cache budgets of the
500K × 10 experiment. Match the data type and metric to your own index.

```sh
export NEIGHBORCACHE_NCACHE_CAP_NODES=382654
export NEIGHBORCACHE_SHARED_PAGE_CACHE_PAGES=3200
export NEIGHBORCACHE_DCACHE_WRITER_THREADS=4
export NEIGHBORCACHE_ROLE_DCACHE_PAGES=1818182
export MERIT_TRY_PARENT_DEDUP=1

build/merit/apps/search_disk_index \
    --data_type int8 --dist_fn l2 --index_path_prefix "$INDEX" \
    --mem_index_path "$NAV" --mem_L 8 --query_file "$QUERIES" \
    --gt_file null --recall_at 10 --search_list 32 --beamwidth 8 \
    --num_threads 10 --num_nodes_to_cache 0 --enable_query_sector_cache \
    --result_path "$OUTPUT"
```

Use a separate working directory for each run's counters. For a pre-striped
dual-SSD layout, set the [graph and D-cache paths](diskann/README-path-seed.md)
and `MERIT_ROTATE_MODE=3` for the measured writer schedule. Follow the
[experiment instructions](AGENTS.md) before timing SSD runs.

The scheduler shares in-flight reads for candidates on the same D-cache page.
Completion order can change which parent discovers a node and which groups
enter the cache. Measure recall and page writes alongside throughput.
`n_hops` counts submission batches in pipeline mode and `io_us` covers AIO
submission and polling. Set `MERIT_PIPEANN=0` to compare synchronous beams
with the same navigation graph.

Search falls back to synchronous beams without a navigation graph or path
cache, or when using filters, static cached neighborhoods, finite I/O limits,
frontier tracing, hotness profiling, replica recovery or multi-sector records.
The pipeline requires Linux AIO and 4 KiB sectors.

## Navigation graph

`$NAV` names a static Vamana graph. Its companion files `$NAV.data` and
`$NAV.tags` contain sample vectors and one uint32 disk node ID per row.
Use the original vector dimensions, type and metric. Each tag must identify
the corresponding node in the disk layout. The query starts with up to
`min(mem_L, L)` tagged nodes scored with the disk PQ table. Each start is
a root for learning seed groups. Budget the graph separately from N-cache.

To sample 1% of a float L2 dataset and build a graph in a new location,
run the following commands from the repository root.

```sh
cmake --build build/merit -j --target gen_random_slice build_memory_index
build/merit/apps/utils/gen_random_slice float base.bin sample 0.01
build/merit/apps/build_memory_index --data_type float --dist_fn l2 \
    --data_path sample_data.bin --index_path_prefix nav -R 48 -L 128
cp sample_ids.bin nav.tags
```

## Other builds and tests

The direct `diskann` build uses the [original path cache](diskann/README-path-seed.md)
and shares the same scheduler. The bounded configuration above also needs
the quota and eviction code assembled by `prepare.py`.

```sh
cmake -S diskann -B build/native -DCMAKE_BUILD_TYPE=Release -DUNIT_TEST=ON
cmake --build build/native -j --target search_disk_index check_pipe_search
ctest --test-dir build/native -R check_pipe_search --output-on-failure
cmake -S neighborcache_backend -B build/backend -DCMAKE_BUILD_TYPE=Release
cmake --build build/backend -j
ctest --test-dir build/backend --output-on-failure
```

[Engine integration](neighborcache_backend/README.md) · [Experiment ledger](experiments/neighborcache_alignment/EXPERIMENTS.md)
