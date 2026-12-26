# MERIT + Nav + PipeANN

MERIT starts DiskANN search from a tagged graph in RAM and groups related
nodes into 4 KiB SSD pages. The SPACEV100M profile combines two ways of using
prefetched nodes with pipelined graph reads and exact reranking.

* Before refilling graph reads, check up to three unexpanded candidates
  behind the head. A prefetched candidate can expand first when its squared
  PQ distance is at most 1.05 times the head's. The head stays eligible.
* When the candidate list is full, use already resident adjacency lists of
  rejected children to score unseen neighbors one hop further. This step
  uses PQ codes in memory. Candidates that qualify can trigger later reads.

The profile uses 15 slots per page, packed 27-bit neighbor IDs and a delta
log for cache updates. Available vector space goes to internal nodes first.
Each query keeps up to seven graph reads and two speculative vector reads in
flight. Exact reranking uses the best 34 expanded candidates by PQ score.
GCC builds prefetch 40-byte PQ codes and score four candidates at a time.

## Build the bounded cache on Linux

The SPACEV100M configuration uses the [dynamic quota cache](experiments/neighborcache_alignment/eviction_seed_packing/dynamic_quota/README.md)
with separate leaf and internal LRUs. Start from a Git checkout with the
[DiskANN dependencies](diskann/README.md), libaio, zstd and GNU patch installed.
Choose a new source directory for each preparation.

```sh
python3 experiments/neighborcache_alignment/eviction_seed_packing/prepare.py \
    --fusion build/merit-source
cmake -S build/merit-source -B build/merit -DCMAKE_BUILD_TYPE=Release
cmake --build build/merit -j --target search_disk_index
```

## Search

Use Linux AIO with 4 KiB sectors, a full-vector disk index, a navigation
graph and fresh output paths. The profile targets 100-dimensional int8 L2
data, at most 64 neighbors per node and at most 2^27 nodes.
The path cache requires aligned coordinate records of at most 100 bytes.
The prepared fusion build requires the pipeline and a bounded cache. Use
the earlier `--dynamic-quota` build for synchronous beams, filtering or the
previous cache layout.

Set `INDEX`, `NAV`, `QUERIES` and `OUTPUT` to the input index prefix, tagged
memory graph prefix, query file and a new output prefix. Use a separate
working directory for counters or run the following from a clean checkout.
For a pre-striped dual-SSD layout, also set the [graph and D-cache paths](diskann/README-path-seed.md).
Follow the [experiment instructions](AGENTS.md) before timing SSD runs.

```sh
. experiments/neighborcache_alignment/eviction_seed_packing/fusion/spacev.env
build/merit/apps/search_disk_index \
    --data_type int8 --dist_fn l2 --index_path_prefix "$INDEX" \
    --mem_index_path "$NAV" --mem_L 32 --query_file "$QUERIES" \
    --gt_file null --recall_at 10 --search_list 32 --beamwidth 7 \
    --num_threads 10 --num_nodes_to_cache 0 --neighborcache_memory_gb 0 \
    --enable_query_sector_cache --result_path "$OUTPUT"
```

The [SPACEV profile](experiments/neighborcache_alignment/eviction_seed_packing/fusion/spacev.env)
enables both strategies. After sourcing it, set `MERIT_NEAR_PREFETCH=0` or
`MERIT_PQ_LOOKAHEAD=0` to disable either one independently. The binary alone
leaves both off. Completion order and the cache contents can affect recall.

The profile also sets `MERIT_FAST_VISITED=1`. On x86-64 with AVX-512F,
each search worker uses a 1 MiB table to check visited node IDs during
ordinary expansion and one-hop lookahead. Each 64-byte bucket holds 16
full IDs. Overflow goes to the original exact set, which also handles all
IDs on CPUs without AVX-512F. Set `MERIT_FAST_VISITED=0` after sourcing
the profile to use the original set alone. Build on the target machine
when using the native Release flags.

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
and the original rolling scheduler. The fusion build above also uses the
quota and eviction code assembled by `prepare.py`. Run its in-memory checks
after preparing the source tree.

```sh
c++ -std=c++17 -O2 -fopenmp -Ibuild/merit-source/include \
    experiments/neighborcache_alignment/eviction_seed_packing/fusion/check_fusion.cpp \
    -latomic -o build/check_fusion
build/check_fusion
```

```sh
cmake -S diskann -B build/native -DCMAKE_BUILD_TYPE=Release -DUNIT_TEST=ON
cmake --build build/native -j --target search_disk_index check_pipe_search
ctest --test-dir build/native -R check_pipe_search --output-on-failure
cmake -S neighborcache_backend -B build/backend -DCMAKE_BUILD_TYPE=Release
cmake --build build/backend -j
ctest --test-dir build/backend --output-on-failure
```

[Engine integration](neighborcache_backend/README.md) · [Experiment ledger](experiments/neighborcache_alignment/EXPERIMENTS.md)
