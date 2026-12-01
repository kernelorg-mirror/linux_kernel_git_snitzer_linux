# Round 235: where `nfs_direct_read_completion` spends its time

## Why

Round 234: `nfs_direct_read_completion` takes 0.69% of the client's
samples on build 554 and 1.34 to 1.38% on 559, while the function is
the same machine code on both and no NFS change reaches it.  Its own
time is the loop over a READ's pages (each page's flags and refcount,
the `dreq` and the request list), so the guess is more cache misses on
559, perhaps from where the scheduler's LLC-aware balancing
(`kernel/sched/fair.c`) runs the completing kworkers relative to fio.
Mike, 1 December: "yes, run the annotate profile on 554 then 559".

## What it runs

[annot235.sh](annot235.sh), once on each client kernel (554 now, then
559 after the client's reboot): one READ pass at `RUNTIME=55` and,
from the load's 25th second, 8 s of `perf record -a` at 999 Hz on the
client (no call graphs), kept in `/root/zc-perf-235/` there.  From it:

- `perf annotate` of `nfs_direct_read_completion`: which instructions
  take its samples (a page's refcount decrement, its flags, the lock,
  the list);
- every sample's CPU and command: the function's samples, the
  kworkers' and fio's on each of the client's NUMA nodes (CPUs 0-23,
  24-47).

## What would decide it

The same instructions hot on both kernels and the same split by node,
with each costing more on 559: the data is further away (cache misses),
and the node split or the placement is the next thing to look at.  A
different split by node on 559: the scheduler moved the work.

## Results

**554, t2-r2036: RERUN, 80.71 GB/s**, no new kernel warning, drives a
10.2 to 10.3, b 9.9 to 10.0, settled after.  384,095 samples;
`nfs_direct_read_completion` 2,448 (0.637%, as round 234's 0.69%), on
node 0 1,107 and node 1 1,341.  kworkers 97.9 k / 96.8 k samples on
nodes 0 / 1, fio 2.25 k / 2.27 k.

**89% of the function's samples are one load: the page's flags.**
86.43% on `test $0x40,%al` and 2.82% on the `mov (%rdi),%rax` before
it, which reads `req->wb_page->flags` for `PageCompound()` (bit 6,
`PG_head`): the first touch of the user's page's `struct page` in the
completion, a cache miss (the sample lands on the instruction after
the load).  Its `_refcount` is on the same 64-byte line, last written
by the `get_page()` that pinned the page when the READ was issued, on
the submitting CPU.  Everything else in the function is 1.5% or less
an instruction.
