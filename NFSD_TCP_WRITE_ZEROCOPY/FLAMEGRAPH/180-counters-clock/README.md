# FLAMEGRAPH round 180: the counters and the clock

Mike, 23 November: "yes, do our two and fold in rq_stime too", from
round 179's t2-r1513 (3.81 M IOPS on sunrpc AC4A and nfsd 3B32), whose
counter adds and clock reads cost about 0.65 us a READ on nfsd's CPUs
(the table at the end of `../179-lent-refs/README.md`).

## The changes

Three code commits in sunrpc, one change each:

- `d57751ef30a70` "SUNRPC: Check the rtc pool's parked ceiling only
  when it can be reached".  `svc_rtc_fast()` compared the pool's parked
  count with the service ceiling (`SVC_RTC_CONN_PARKED` a thread) on
  every call, reading the `percpu_counter`'s shared count.  Every
  parked call holds a pool rqst and the pool is capped at the ceiling,
  so the compare runs only while the pool holds at least that many: at
  512 threads the ceiling is 16384, the pool peaks at 768, and it never
  runs.  The service-ceiling KUnit case (`rtc_e2e_pool_serv_ceiling`,
  the pool at its cap of 32 with all 32 parked) still falls back as
  `serv_full`.
- `f513ed2f9167d` "SUNRPC: Take the rtc pool's parked high water only
  at a fold".  `svc_rtc_park()` read the shared count after every park
  for the decay's high water; it now reads it only when this CPU's delta
  reads 0 after the add, a fold, about once in 64 parks.  The pool's
  fill and decay sum the count exactly, as before.
- `eeec02ae6659b` "SUNRPC: Take an rtc call's start time only while its
  latency is traced".  `rq_stime` is read by `svc_stats_latency` and by
  nfsd's `rpc_status` listing, which walks the thread lists only; an
  rtc pool rqst is on none, so an rtc call (`RQ_RTC_TRY`) reads the
  clock only while the tracepoint is on.  A thread's calls as before.

**Not in this round: the receive region's copy counters**
(`rx_loan_copies_count`, 0.069 us a READ).  `net/core/rx_loan.c` is
built into the kernel (`CONFIG_RX_LOAN=y`, no module), so a change to
it cannot be swapped in like sunrpc and waits for a kernel.

sunrpc 60CB (`60CB9D745CEEB736E0FF2AB`, `$L/sunrpc-180-counters`, built
from `eeec02ae6659b`; 465 exports, none of another version than
AC4A's) against AC4A, nfsd 3B32 beside both:
[ab-counters.sh](ab-counters.sh), four pairs (round 177 found single
counters below the spread between runs), then the WRITE and READ
passes on 60CB, then AC4A back in `updates/` until Mike decides.

## The copy counters, for the next gitlab build

Mike, 23 November: "yes, write the commit for the next gitlab build".

- `605737aaa7b73` "net: rx_loan: count a unit's copies to one counter"
  (code).  `rx_loan_copies_count()` added each copied unit to the
  host-wide per-CPU counter and to the consumer's own, four adds on two
  lines; it now adds to the consumer's own only, or to the host-wide
  counter when there is none.  `rx_loan_copies_read()` sums the
  host-wide counter and every consumer that has a counter
  (`rx_loan_copies_owners`, from the counter's allocation), and
  `rx_loan_consumer_destroy()` folds a consumer's count into the
  host-wide counter first, both under `rx_loan_copies_lock`: the totals
  are the same.  `struct rx_loan_consumer` gains `copies_node`, so
  sunrpc and nvmet are built with the kernel.
- `8df8d481cef33` (KUnit tests): the copies case also checks the
  host-wide total across a destroy, and a unit counted to no consumer.

Both compiled on their own against build 546's headers with `W=1` and
`-Werror` (`rx_loan.o`, `rx_loan_kunit.o`), nothing linked.
`CONFIG_RX_LOAN` is `bool`: neither runs before a kernel built from
the tip boots, where t2-r1513's `rx_loan_copies_count` (0.069 us a
READ) is the figure to set it against.

## Results: 60CB against AC4A

[ab-counters.sh](ab-counters.sh), nfsd 3B32 beside both, every run
with no new kernel warning and the audit at the settled setting:

| run | sunrpc | M IOPS | server us a READ | nfsd CPUs, from samples |
|---|---|---|---|---|
| t2-r1514 | 60CB | 3.79 | 12.83 | 11.25 |
| t2-r1515 | AC4A | 3.79 | 12.83 | 11.38 |
| t2-r1516 | 60CB | 3.81 | 12.77 | 11.28 |
| t2-r1517 | AC4A | 3.74 | 13.18 | 11.72 |
| t2-r1518 | 60CB | 3.74 | 13.18 | 11.50 |
| t2-r1519 | AC4A | 3.83 | 12.87 | 11.36 |
| t2-r1520 | 60CB | 3.77 | 13.07 | 11.56 |
| t2-r1521 | AC4A | 3.83 | 12.70 | 11.17 |
| **60CB** | | **3.78** | **12.96** | **11.40** |
| **AC4A** | | **3.80** | **12.90** | **11.41** |

The leaves each commit aims at, the average of four runs a side (us a
READ on nfsd's CPUs):

| | 60CB | AC4A | change |
|---|---|---|---|
| `rq_stime`'s `ktime_get` in `svc_xprt_recv_call` | 0.000 | 0.047 | -0.047 |
| `__percpu_counter_compare` in `svc_rtc_fast` | 0.000 | 0.005 | -0.005 |
| `svc_rtc_fast`'s own | 0.031 | 0.026 | +0.005 |
| `svc_rtc_after_process` and `svc_rtc_park`'s own | 0.054 | 0.042 | +0.012 |
| the parked count's `percpu_counter_add_batch` | 0.061 | 0.060 | +0.001 |

- **`eeec02ae6659b` (`rq_stime`) takes 0.047 a READ off.**
- **The two parked-count commits take nothing off.**  The compare cost
  0.005; `svc_rtc_park()` is no longer inlined and reads its CPU's
  delta, and `svc_rtc_fast()` reads `pool->nr`, together about as much
  again or more.  The count's cost is its two adds (0.06), each a miss
  on the CPU's own line, which neither touches.
- The runs' spread on one build (11.17 to 11.72) is ten times what the
  three change, so IOPS and the run summaries do not tell the builds
  apart, as in round 177.

Passes on 60CB: WRITE t2-r1522 77.82 GB/s (PASS, no drive stepped
down), READ t2-r1523 82.29 GB/s (PASS, each drive 10.2 to 10.3, rings
25 and 25%, nfsd 25%).  AC4A is back in `updates/` beside nfsd 3B32,
for Mike to decide.

## rq_stime kept, the parked-count commits reverted

Mike, 23 November: "yes, keep rq_stime and drop the two parked-count
commits ... lets test with them reverted.  we'll settle that.  And
then I'll do a gitlab build of the rx_loan change.  Then we can
revisit the parked-count as the next round".

- Reverted at the tip: `7c7443b137f27` (of `f513ed2f9167d`, the high
  water at a fold) and `e57fe55efa679` (of `d57751ef30a70`, the
  ceiling).  sunrpc's source is AC4A's with `eeec02ae6659b` only.
- sunrpc 5C3E (`5C3EB57139D50BC5C69EE53`, `$L/sunrpc-180-stime`, built
  from `e57fe55efa679`; 465 exports, none of another version) beside
  nfsd 3B32: [settle-stime.sh](settle-stime.sh) runs the WRITE pass
  (t2-r1524) and the READ pass (t2-r1525), and 5C3E stays in
  `updates/` if both pass.
- **Next, Mike's gitlab build** with the rx_loan copy counters
  (`605737aaa7b73`, `8df8d481cef33`), then **the next round: the
  parked count on a line that is already hot.**  Its two
  `percpu_counter_add_batch()` calls a READ (0.06 us) are each a miss on
  the CPU's own line of `pool->parked`, which nothing else on the call
  path writes; the count could sit beside per-CPU state the call
  writes anyway (the rtc pool's free-list shard, say), with the pool's
  sizing summing it as now.

**5C3E settled:** WRITE t2-r1524 77.86 GB/s (PASS, no drive stepped
down), READ t2-r1525 81.65 GB/s (PASS; each drive 10.1 to 10.2, rings
26 and 28%, nfsd 26%), no new kernel warning, and the audit at the
settled setting after.  5C3E stays in `updates/` beside nfsd 3B32; AC4A
is kept in `$L/sunrpc-178-scanfix`.  The drives read below round 179's
10.2 to 10.4, so a second READ pass follows (t2-r1526).

A second READ pass on 5C3E, t2-r1526: 79.66 GB/s (PASS; each drive 9.8
to 9.9, rings 30 and 32%, nfsd 25%), the pattern of round 179's
t2-r1508 on AC4A.  [ab-readpass-stime.sh](ab-readpass-stime.sh) runs
READ passes in turns, t2-r1527 AC4A, r1528 5C3E, r1529 AC4A, r1530
5C3E, then leaves AC4A in `updates/` until Mike decides.

### The READ passes in turns

| run | sunrpc | GB/s | each drive | rings a / b | client retransmits |
|---|---|---|---|---|---|
| t2-r1525 | 5C3E | 81.65 | 10.1 to 10.2 | 26 / 28% | 27 |
| t2-r1526 | 5C3E | 79.66 | 9.8 to 9.9 | 30 / 32% | 19 |
| t2-r1527 | AC4A | 82.42 | 10.2 to 10.3 | 22 / 25% | 20 |
| t2-r1528 | 5C3E | 82.26 | 10.2 to 10.3 | 23 / 24% | 16 |
| t2-r1529 | AC4A | 81.39 | 10.1 to 10.2 | 28 / 28% | 14 |
| t2-r1530 | 5C3E | 82.15 | 10.2 to 10.3 | 21 / 25% | 26 |

Every pass a PASS with no new kernel warning, nfsd's CPUs 25 to 27%
busy in each.  **The slow passes follow no build:** AC4A and 5C3E each
read 82.2 to 82.4 at 10.2 to 10.3 a drive and each ran slow, and
every slow pass is the same, the drives 100% busy each reading less
and the rings 3 to 8 points busier while sending less, as round 179's
t2-r1508 on the stack before either change.  The retransmits do not
follow them.  AC4A is back in `updates/` beside nfsd 3B32 until Mike
decides on 5C3E.

**5C3E kept (Mike, 23 November: "keep 5C3E, then profile the [slow] READ
passes")**: it is back in `updates/` beside nfsd 3B32, the audit at the
settled setting.
