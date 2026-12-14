# Cache Hierarchy Simulator (C)

A trace-driven simulator for a configurable two-level cache hierarchy (L1 + optional L2) with
**stream-buffer prefetching**. It replays a memory-access trace and reports hit/miss behaviour,
writebacks, prefetch activity and total memory traffic.

## Features
- One generic `CACHE` module that can be stacked into any number of levels
- Any size, associativity (direct-mapped to fully associative) and block size
- **LRU** replacement, **write-back + write-allocate** policy
- **Stream-buffer prefetcher** on the last-level cache: N buffers × M blocks, every entry searched,
  LRU among buffers, streams continue on buffer hits and stay in sync with demand accesses
- Prints final cache and stream-buffer contents (MRU → LRU) and 17 statistics

## Build & run
```bash
make
./sim <BLOCKSIZE> <L1_SIZE> <L1_ASSOC> <L2_SIZE> <L2_ASSOC> <PREF_N> <PREF_M> <trace_file>

# 16 B blocks, 1 KB direct-mapped L1, 8 KB 4-way L2, 3 stream buffers of 4 blocks
./sim 16 1024 1 8192 4 3 4 traces/gcc_trace.txt
```
`L2_SIZE = 0` means no L2. `PREF_N = 0` disables prefetching.

Trace format: one access per line, `r` or `w` followed by a hex address (`r ffe04540`).

## Example output (measurements)
```
a. L1 reads:                   63640
b. L1 read misses:             10728
e. L1 miss rate:               0.1922
h. L2 reads (demand):          19221
i. L2 read misses (demand):    2384
n. L2 miss rate:               0.1240
p. L2 prefetches:              15401
q. memory traffic:             21835
```

## Tests
`./run_tests.sh` builds the simulator and checks it against 8 reference runs in `validation/`
(L1 only, L1+L2, with and without prefetching).
