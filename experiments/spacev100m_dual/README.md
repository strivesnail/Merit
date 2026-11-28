# SPACEV100M dual-SSD comparison

This directory contains the search driver, scoring code and 4 KiB graph router for the six-scheme experiment. The setup uses the original benchmark server. `protocol.json` records the trace fingerprint, search settings and cache budgets. The 500K distinct queries are shuffled across ten visits each. Each point verifies both SSD identities, clears the workload file cache, and records successful TRIM on both mounts before timing search.

## Inputs on the experiment host

The driver reads the measured command templates, indexes, reference distances and workload manifest from the archive paths in `bench.py`. It also uses the verified native graph stripe manifest and the two instrumented DiskANN executables referenced in `suite.py`. Those artifacts are external inputs. The PipeANN executable uses the `pipeann-nmd` branch. The native build recipe and reader in `native_build/` record how the measured DiskANN binaries were linked with the pinned object files.

## Start a new measurement

On the prepared server, first check the experiment ledger and register the run. Run these commands from this directory with the Linux AIO development headers, NumPy and Matplotlib installed.

```sh
run_dir=$(mktemp -d /mnt/nvme2/spacev100m-six-dual.XXXXXXXX)
cp suite.py bench.py cache_control.py protocol.json "$run_dir/"
cc -O2 -shared -fPIC stripe.c -o "$run_dir/stripe.so" -ldl -lpthread
python -u "$run_dir/suite.py"
```

Restart the same driver in the same run directory to resume. Each point stores its command, TRIM receipt, search log, device counters and scored result in its attempt directory. The driver writes `curves.csv`, `curve.png` and `curve.pdf` as points finish. Raw results from the original run are listed in the [experiment ledger](../neighborcache_alignment/EXPERIMENTS.md).
