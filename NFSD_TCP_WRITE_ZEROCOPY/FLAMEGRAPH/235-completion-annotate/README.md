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
