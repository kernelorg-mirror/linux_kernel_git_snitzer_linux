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
  and the DRC's stats (0.034, nearly two LLC misses a READ).  These are
  round 171's ("The per-CPU counters" in
  `../171-profile-545/README.md`), **not pursued (Mike, 20 November:
  "Not worth it")**: a per-CPU conversion grows the export's counters
  with every export and client, for a small saving.

## The commits

Mike, 24 November: "yes, write the two commits".  Asked what the first
costs: no struct grows; the shard array, one a service, goes from 24 to
64 bytes a possible CPU (1.5 to 4 KiB on tardis2's 64), and the second
commit's count fits in that padding while the pool's `percpu_counter`
(a 40-byte header and 64 per-CPU slots) goes.

- `52c001572229d` (code) "SUNRPC: Give each CPU's rtc free list a cache
  line of its own": `struct svc_rtc_shard`, cacheline-aligned, wraps
  each CPU's `struct lwq`.
- `b405fb48c42fa` (code) "SUNRPC: Count the rtc pool's parked calls on
  the CPUs' free lists": an `atomic_t parked` in each shard; the park
  adds to the shard of the CPU that took the rqst, the unpark to the
  one that puts it back; `svc_rtc_pool_parked()` sums them for the fill
  and the decay; the service ceiling is summed only while `pool->nr` is
  at least the ceiling; the high water is taken at growth and decay
  only.  Depends on the first.
- `69663cadec80c` (KUnit tests) "SUNRPC: Sum the rtc pool's parked
  calls over its shards in KUnit": the nine pool checks sum the shards
  where they read the `percpu_counter`.  The suite does not build
  between the second commit and this one.

Built: sunrpc at the first commit (`$L/sunrpc-182-shard`, 38BE; 289 of
its 465 exports re-versioned, since the struct reaches `struct
svc_serv`), and the whole stack at the third with build-svcstack.sh
(`$L/svcstack-182-parked/stack`: sunrpc **BEBF**
`BEBFD8311197657450651EA`, nfsd 3B32's source against it, lockd,
auth_rpcgss and the rest; every import at its version), no warning;
`svc_xprt.o` and `svc_rtc_kunit.o` again with `W=1 -Werror`, clean.
Nothing has run.

## The rtc suite on BEBF, then the A/B

Mike, 24 November: "yes, run the KUnit suite first then the A/B".
[kunit-svcrtc.sh](kunit-svcrtc.sh) keeps `updates/`'s 5C3E and 3B32 in
`/var/tmp/zc-run-logs/kunit-svcrtc-182/stackA/`, puts the BEBF stack in
`updates/` with swap-sunrpc.sh, then runs `svc_rtc_kunit` as round 175
did (last 46 of 46, 22 November); its record is
`/var/tmp/zc-run-logs/kunit-svcrtc-182/`.  **If tardis2 goes down in
it**, the plan is `HANDOFF-kunit-all.md`; BEBF is then in `updates/`
and loads at boot, so to go back put `stackA/`'s two modules in
`updates/` (`STACK=<that dir> SUNRPC_KO=none swap-sunrpc.sh`, or by hand
and `depmod -a` before nfsd starts).  The pool cases
(`rtc_e2e_pool_*`, the service ceiling and the decay among them) read
the count the commits move.

**46 of 46 (24 November, 03:31)**: `svc_rtc_kunit` (suite
`9E3B3B5FAFD006B5AE3F326`) on sunrpc BEBF and its stack's nfsd, every
case passing, the pool cases among them, no kernel warning, the settled
setting restored.  BEBF stays in `updates/`; 5C3E and 3B32 are in
`kunit-svcrtc-182/stackA/`.

Before the A/B, `swap-sunrpc.sh`'s `STACK=dir` was made to take out the
set before it: from BEBF's eight modules back to A's two it would have
left BEBF's lockd, auth_rpcgss and the rest in `updates/`, built
against BEBF's export versions.

[ab-parked.sh](ab-parked.sh): t2-r1560 to r1567, B and A in turns,
profile-place.sh at settled-iops with parked.awk on each cycles record;
then on B the WRITE pass (t2-r1568), the READ pass (r1569) and
profile-parked.sh's miss record (r1570); then A and its miss record
(r1571).  A stays in `updates/` after.

## Results: BEBF against 5C3E

Every run with no new kernel warning and the audit at the settled
setting.  us a READ on nfsd's CPUs from each cycles record (parked.awk):

| run | sunrpc | M IOPS | server us a READ | park add | unpark add | shard dequeue | after_process own | unpark own | together |
|---|---|---|---|---|---|---|---|---|---|
| t2-r1560 | BEBF | 3.74 | 12.66 | | | 0.016 | 0.039 | 0.022 | 0.077 |
| t2-r1561 | 5C3E | 3.71 | 12.94 | 0.032 | 0.030 | 0.052 | 0.040 | 0.012 | 0.165 |
| t2-r1562 | BEBF | 3.81 | 12.93 | | | 0.014 | 0.039 | 0.021 | 0.074 |
| t2-r1563 | 5C3E | 3.83 | 12.87 | 0.032 | 0.029 | 0.052 | 0.048 | 0.010 | 0.172 |
| t2-r1564 | BEBF | 3.88 | 12.70 | | | 0.018 | 0.040 | 0.022 | 0.080 |
| t2-r1565 | 5C3E | 3.76 | 12.94 | 0.032 | 0.031 | 0.054 | 0.044 | 0.012 | 0.172 |
| t2-r1566 | BEBF | 3.88 | 12.54 | | | 0.016 | 0.043 | 0.021 | 0.080 |
| t2-r1567 | 5C3E | 3.77 | 13.07 | 0.031 | 0.028 | 0.047 | 0.040 | 0.012 | 0.157 |
| **BEBF** | | **3.83** | **12.71** | | | | | | **0.077** |
| **5C3E** | | **3.77** | **12.96** | | | | | | **0.166** |

- **0.089 us a READ off, the same in every pair**: the shard's dequeue
  0.035 (its own line), the two `percpu_counter` adds 0.061, against
  the unpark's atomic at 0.010; the park's atomic does not show
  (`svc_rtc_after_process`'s own reads the same on both).
- The runs' totals move more (0.06 M IOPS, 0.25 us a READ), within
  their spread as in round 180.
- On BEBF: WRITE pass t2-r1568 **77.86 GB/s** (PASS, no drive stepped
  down), READ pass t2-r1569 **82.32 GB/s** (PASS; each drive 10.2 to
  10.3, rings 20 and 20%, nfsd 26%).

**Stopped there (Mike: "do we really need a miss profile? The change is
a slam dunk.. it works.."):** ab-parked.sh was stopped after t2-r1570's
load (profile-parked.sh on BEBF: 3.75 M IOPS, 13.14 us a READ with the
miss record beside it), before its analysis and before it put 5C3E
back; t2-r1571 never ran.  **BEBF stays in `updates/`**: the stack of
eight from `$L/svcstack-182-parked/stack`, nfsd 3B32's source among
them; 5C3E and 3B32 are in `$L/kunit-svcrtc-182/stackA/`.

## Round 182 done

- **Kept:** `52c001572229d` and `b405fb48c42fa` (code) and
  `69663cadec80c` (KUnit tests), on tardis2 as the BEBF stack in build
  546's `updates/`: 0.089 us a READ off the parked count's path in
  every pair, `svc_rtc_kunit` 46 of 46, WRITE 77.86 and READ 82.32 GB/s.
- **Fixed on the way:** `swap-sunrpc.sh`'s `STACK=` now replaces the set
  before it (`6ef2ea6e70e5e`).
- **Not a next round:** the stats counters beside the parked count in
  the profile (round 171, "Not worth it").
- **Next (Mike, 24 November: "we still need to try the rx_loan change
  that I built a new kernel for with gitlab"):** the kernel with the
  receive region's copy counters (`605737aaa7b73`, `8df8d481cef33`;
  round 180's README).  `updates/` is per kernel, so BEBF loads only on
  build 546: a kernel built from before `52c001572229d` boots without
  round 182's commits.
