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
