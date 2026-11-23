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
