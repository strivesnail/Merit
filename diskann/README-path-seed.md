# Path-seed cache

On Linux, enable the path cache with a positive `NEIGHBORCACHE_NCACHE_CAP_NODES` or a positive `--neighborcache_memory_gb` budget. Use a fresh result prefix for each run. The writer creates `<prefix>_pathseed.data` exclusively.

At query completion, expanded parents at depth 3 or greater are grouped with their expanded children. Up to three consecutive new seeds in expansion order share a 4 KiB page if the union fits (at most ten records, including the seeds). Later queries can append members; a full page spills into an additional page owned by the seed receiving the new children. Lookup checks N-cache, then checks the seed and parent page directories. Reading a page makes its other members available in the prefetch cache.

With the [in-memory navigation graph](../README.md#navigation-graph) enabled, the default Linux scheduler can expand ready candidates while other reads are outstanding. A slot owns its read buffer until completion. Multiple candidates in a query can share an outstanding D-page read. Each query expands up to two ready candidates before refilling slots.

For synchronous beams (`MERIT_PIPEANN=0`), DiskANN reuses its beam and I/O request buffers across rounds of a query. A query remembers up to 64 positive parent-seed directory lookups and checks each seed's current pages on every access. In rounds with both resident nodes and disk reads, the Linux reader submits the batch first. The query thread can then compute distances for resident nodes before waiting for completion. Candidate insertion and visited-set updates keep their original beam order. The search I/O timer includes any computation overlapped with the read.

At query completion, DiskANN batches reads of old D pages needed for partial-page updates. Each append rechecks the current page under its lock and uses the retrieved prefix only if it covers every existing slot. Background workers write the completed pages.

Set `NEIGHBORCACHE_SHARED_PAGE_CACHE_PAGES` for prefetch capacity (at least 64 pages), `NEIGHBORCACHE_DCACHE_WRITER_THREADS` for the number of background writers (default 4), and `MERIT_PATH_QUEUE_PAGES` for the producer queue limit. To stripe D pages, set `MERIT_D_ODD` to the second output file. For a pre-striped base graph, set `MERIT_GRAPH_LOGICAL` to the logical graph filename and `MERIT_GRAPH_EVEN` and `MERIT_GRAPH_ODD` to the compact even- and odd-sector files. Both use 4 KiB sectors.
