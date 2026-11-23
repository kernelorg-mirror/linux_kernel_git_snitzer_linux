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
