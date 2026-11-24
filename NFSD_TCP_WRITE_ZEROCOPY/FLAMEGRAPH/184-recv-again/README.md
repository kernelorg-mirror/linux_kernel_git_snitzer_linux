# Round 184: an rtc pass takes the connection's next call itself

Mike, 24 November: "go straight to the re-enqueue round", from round
183's profile run t2-r1576 (build 550, round 182's stack: 3.90 M
IOPS, 12.64 us of the server's CPU a READ).

## What the profile shows

Every rtc pass receives one call (`svc_rtc_fast()`).  When the
connection has more data queued, that receive's `svc_xprt_received()`
enqueues the transport again: `svc_xprt_enqueue()` →
`svc_rtc_divert()` → `svc_rtc_kick()`, which pins the connection
(`svc_xprt_get()`, `svc_rtc_active_get()`) and queues its work item
behind the pass that is running.  So each further call pays a
`queue_work_on()` and another trip through `worker_thread()`.  In
t2-r1576, us a READ on nfsd's CPUs:

| what | us a READ |
|---|---|
| `svc_xprt_received` under `svc_tcp_recvfrom` | 0.332 |
| of it `svc_xprt_enqueue` → `svc_rtc_kick` → `svc_rtc_queue_pinned` → `queue_work_on` | 0.144 |
| `_raw_spin_unlock_irq` in `worker_thread` (the pool's lock, a pass's dequeue) | 0.12 |

No earlier round has tried it.

## The change

`ab9210f950605` ("SUNRPC: Take a connection's next call in the same
rtc pass"): when `svc_rtc_divert()` runs in task context with the
connection's active work item as `current_work()`, it is the pass's
own receive.  It sets `SVC_RTC_AGAIN` instead of kicking, and the pass
loops back to its completions and next receive, up to
`SVC_RTC_RECV_BUDGET` (4) calls, before it drains its sends.  A mark it
does not take (its budget spent) is kicked as the pass's last step,
after `svc_rtc_hold_recv()`.  The flag is a new value in an anonymous
enum, so no export changes version: `sunrpc.ko` FC56
(`FC56D9E8FBA1890A2C78E65`, built with `build-sunrpc.sh` into
`/var/tmp/zc-run-logs/sunrpc-183-again`) has BEBF's 476 exports at
BEBF's versions, and goes into `updates/` beside the rest of round
182's stack (`…/sunrpc-183-again/stackB`).

What to look for: `svc_xprt_received`'s share and `queue_work_on`
falling, the rtc stats' `runs` falling against `diverted`, the server's
us a READ, and the rate.  A pass that takes 4 calls holds back the
other connection on its CPU (two a CPU at settled-iops): the
completion p99 beside the rate.

## The A/B

[ab-again.sh](ab-again.sh): t2-r1577 B (FC56), r1578 A (BEBF), ...
r1582 A, each round 175's profile-place.sh at settled-iops; then on B
the WRITE pass (t2-r1583) and the READ pass (t2-r1584).
