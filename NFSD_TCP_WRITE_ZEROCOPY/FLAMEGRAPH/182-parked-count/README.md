# FLAMEGRAPH round 182: the rtc pool's parked count

Mike, 24 November: "now we need to carry on with the plan.. but tweak
it so that in parallel we make progress on next rounds: 1) I start
building the kernel with gitlab to get the rx_loan copy-counters 2)
while that builds we get onto the next round being: The parked count on
a hot line in rtc", then "so to start on the parked count, please do a
profile run with focus on parked count".

Round 180 found the parked count's two `percpu_counter_add_batch()`
calls a READ (`svc_rtc_park()` and `svc_rtc_unpark()`, 0.06 us) each a
miss on the CPU's own line of `pool->parked`, which nothing else on the
call path writes, and its two commits that read the count less took
nothing off (both reverted).  A real fix moves the count onto a line
the call writes anyway.

## What t2-r1546's record already shows

Round 181's IOPS run at recycle 128, its cycles record through
[parked.awk](parked.awk), us a READ on nfsd's CPUs:

| | us a READ |
|---|---|
| `percpu_counter_add_batch` from `nfsd_finish_read` (nfsd's read stats) | 0.092 |
| from `svc_xprt_recv_call` (the pool's `sp_messages_arrived`) | 0.069 |
| from `nfsd_cache_lookup` (the DRC's stats) | 0.033 |
| **from `svc_rtc_after_process` (the park, inlined)** | **0.032** |
| **from `svc_rtc_unpark`** | **0.031** |
| `__lwq_dequeue` from `svc_rtc_fast` (the pool's free-list shard) | 0.058 |
| `svc_rtc_after_process`'s own | 0.043 |

The parked count is 0.063 of the 0.224 us a READ in
`percpu_counter_add_batch`; nfsd's and sunrpc's stats counters are the
rest.  Every one of nfsd's 48 CPUs both parks and unparks.

## The profile

[profile-parked.sh](profile-parked.sh): profile-place.sh's run at
settled-iops (cycles over seconds 8 to 16), and beside it over seconds
17 to 22 perf record sampling L1D refills, L2 refills and LLC read
misses; parked.awk on each, so the parked count's cost is set in
refills and misses a READ beside the other counters and the shard.
t2-r1558 and r1559, sunrpc 5C3E and nfsd 3B32, recycle 128.

## Results: t2-r1558 and r1559

3.74 and 3.75 M IOPS, 13.35 and 13.14 us of the server's CPU a READ, no
new kernel warning, the audit at the settled setting after each.  A
READ on nfsd's CPUs, the two runs side by side:

| | us (cycles) | L1D refills | L2 refills | LLC read misses |
|---|---|---|---|---|
| **parked count, park** (`svc_rtc_after_process`) | 0.029, 0.032 | 2.16, 2.66 | 0.26, 0.29 | 0.13, 0.13 |
| **parked count, unpark** (`svc_rtc_unpark`) | 0.031, 0.031 | 0.83, 1.13 | 0.68, 0.83 | 0.14, 0.12 |
| free-list shard, `__lwq_dequeue` < `svc_rtc_fast` | 0.054, 0.052 | 0.58, 0.65 | 0.81, 0.73 | 0.23, 0.21 |
| `svc_rtc_after_process`'s own | 0.047, 0.047 | 0.77, 0.85 | 0.48, 0.51 | 0.39, 0.42 |
| nfsd's read stats (`nfsd_finish_read`) | 0.088, 0.092 | 6.30, 6.39 | 3.98, 4.08 | 0.69, 0.69 |
| `sp_messages_arrived` (`svc_xprt_recv_call`) | 0.073, 0.074 | 1.14, 1.16 | 1.17, 1.18 | 0.12, 0.13 |
| the DRC's stats (`nfsd_cache_lookup`) | 0.034, 0.034 | 1.52, 1.87 | 0.43, 0.41 | 1.75, 1.91 |

- **The parked count's adds miss**: each park takes about two L1D
  refills (the counter's header line and this CPU's slot), each unpark
  about one and most of an L2 refill, and about one in eight of either
  reaches past the LLC.
- **What is on those lines.**  `percpu_counter_add_batch()` (arm64's
  cmpxchg variant) reads `fbc->counters` from the counter's header,
  then compare-and-swaps this CPU's slot.  The header holds the lock,
  `count` and `counters` on one line (pahole: 40 bytes), and every
  fold, any CPU's 64th add of a sign, writes `count` under the lock:
  every CPU then misses on its next read of the header.  The skid does
  not separate the two loads (two instructions apart).
- **The shard misses too, and why**: `pool->shard` is a `kcalloc`
  array of `struct lwq`, 24 bytes each, so two or three CPUs' free
  lists share a 64-byte line and each get and free on one CPU takes
  it from the others.
- **Park and unpark run where the shard is written.**  A call's
  `svc_rtc_fast()` takes its rqst from this CPU's shard and
  `svc_rtc_after_process()` parks it on the same work item;
  `svc_rtc_pool_put()` unparks and at once puts the rqst on this
  CPU's shard.  Every one of nfsd's 48 CPUs does both.
- **The other counters cost more than the parked count**: nfsd's read
  stats (0.09 us, four L2 refills a READ), `sp_messages_arrived` (0.07)
  and the DRC's stats (0.034, nearly two LLC misses a READ).
