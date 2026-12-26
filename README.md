# MERIT NeighborCache (NC)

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

## Build NC on Linux

The preparation script applies the eviction, quota and fusion layers in
order to produce one NC implementation. Start from a Git checkout with the
[DiskANN dependencies](diskann/README.md), libaio, zstd and GNU patch installed.
Choose a new source directory for each preparation.

```sh
python3 experiments/neighborcache_alignment/eviction_seed_packing/prepare.py \
    build/merit-source
cmake -S build/merit-source -B build/merit -DCMAKE_BUILD_TYPE=Release
cmake --build build/merit -j --target search_disk_index
```

## Search

Use Linux AIO with 4 KiB sectors, a full-vector disk index, a navigation
graph and fresh output paths. The profile targets 100-dimensional int8 L2
data, at most 64 neighbors per node and at most 2^27 nodes.
The path cache requires aligned coordinate records of at most 100 bytes.
The prepared build uses the fixed-depth pipeline and supports unfiltered
search. It requests transparent huge pages for the 40-byte PQ codes and the
offline directory. The kernel may fall back to normal pages. SSD reads
remain 4 KiB. Lookahead batches the children of multiple prefetched nodes,
prefetches each batch once and filters candidates in groups of 16 on
AVX-512F builds. Equal scores still use the original ID tie-break.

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
    --gt_file null --recall_at 10 --search_list 512 --beamwidth 7 \
    --num_threads 10 --num_nodes_to_cache 0 --neighborcache_memory_gb 0 \
    --enable_query_sector_cache --result_path "$OUTPUT"
```

The [SPACEV profile](experiments/neighborcache_alignment/eviction_seed_packing/fusion/spacev.env)
enables both prefetch strategies and exact visited-node checks. On x86-64
with AVX-512F each query worker uses a 1 MiB table with 16 full IDs per
bucket. Overflow goes to an exact set. Build on the target machine.

### Using a prebuilt D-cache

For a cold start the same executable learns pages from the current search.
To reuse an existing offline image, export these paths **before** launching
the search. All files must correspond to the same graph and neighbor order.
The image files and dataset are external inputs.

```sh
export OFF_ROOT="$DIR/root.u32" OFF_EXTRA="$DIR/fallback.u32"
export OFF_OFFSETS="$PACK/cache.offsets.u32" OFF_REFS="$PACK/cache.refs.u32"
export OFF_PATH0="$SSD0/cache.pages" OFF_PATH1="$SSD1/cache.pages" OFF_PATH2="$SSD2/cache.pages"
export ONLINE_MASK="$COVERAGE" ONLINE_LOG="$OUTPUT.edges"
```

The directory stores one uint32 root reference per node and sorted
(node, parent, reference) uint32 fallback triples. A reference packs the
page number above four slot bits. The offsets array has N+1 entries and
indexes the page IDs in the refs array. Page P resides at page P/3 in
stripe P%3, using integer division. The graph itself can also be striped
by an external I/O adapter independently of these cache files.

The coverage file contains one uint64 per parent, one bit per neighbor
slot. The background writer deduplicates new expansions within a parent,
appends uint32 (parent, child) pairs to a fresh log, and syncs it on drain.
The running search keeps the original image read-only. Incorporating the
new edges into a later image requires a separate offline step.

## DiskANN baseline

Use the unmodified [Microsoft C++ checkout](https://github.com/microsoft/DiskANN/tree/78256bbab4685e1774e78d331e081a153be26823)
in a separate build directory. The `diskann/` directory here is a project
fork. For a three-SSD comparison, use the same external graph striping
adapter for all engines and report it explicitly. For native single-drive
runs, load the original index directly without an adapter.

```sh
git clone https://github.com/microsoft/DiskANN.git build/upstream
git -C build/upstream checkout --detach 78256bbab4685e1774e78d331e081a153be26823
cmake -S build/upstream -B build/official -DCMAKE_BUILD_TYPE=Release
cmake --build build/official -j --target search_disk_index
build/official/apps/search_disk_index \
    --data_type int8 --dist_fn l2 --index_path_prefix "$INDEX" \
    --query_file "$QUERIES" --gt_file null --recall_at 10 --search_list 512 \
    --beamwidth 7 --num_threads 10 --num_nodes_to_cache 0 --result_path "$OUTPUT.official"
```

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

## NC checks

After preparing the source tree, run the in-memory checks.

```sh
c++ -std=c++17 -O2 -march=native -fopenmp -Ibuild/merit-source/include \
    experiments/neighborcache_alignment/eviction_seed_packing/fusion/check_fusion.cpp \
    -latomic -o build/check_fusion
build/check_fusion
```

[Engine integration](neighborcache_backend/README.md) · [Experiment ledger](experiments/neighborcache_alignment/EXPERIMENTS.md)
