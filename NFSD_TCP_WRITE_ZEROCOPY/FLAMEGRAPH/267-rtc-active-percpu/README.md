# Round 267: build 573's IOPS drop, the rtc KUnit counter made per-CPU

Mike, 11 December: "you fixed a massive IOPS drop with commit
bc733abc5cc7… but then after the IOPS run (which you never even shared
the result for) you immediately ran the rtc Kunit suite and it crashed
the system", then "create round 267 and commit it".

This README is written after the fact.  The round ran on 11 December
without a round directory, against AGENTS.md's rule that a round's
README is written as it runs.  What survives is gathered here, and what
was lost is named.

## Why

tardis2 booted build 573 (`7.3.8-24.hs.573.canary.2`, the KUnit suites
built `=m`).  Its IOPS run read a third of build 565's:

- **t2-r2263** (20:19, [t2-r2263.log](t2-r2263.log)): 4 KiB random
  READ, iodepth 96, nconnect 12, two ports.  **1.56 M IOPS** (ports 0.77
  and 0.79 M), completion mean 3.49 ms and p99 5.41 ms.  The server was
  78% busy, the busiest CPU 100%.  The run's own record is
  `/var/tmp/zc-run-logs/t2-r2263/`.
- Build 565 read **4.56 to 4.64 M** on the same run (round 266:
  t2-r2249 4.63 M, t2-r2256 and t2-r2257 4.64 M, t2-r2260 at the
  settled Y 4.56 M).

## What was found

A profile of nfsd's CPUs put **16 µs of the 31 µs a READ cost** in
`svc_rtc_active_put()`, `svc_rtc_pool_get_live()`,
`svc_rtc_should_divert()` and `svc_rtc_recv_step()`.  None of them took
more than 0.09 µs on build 565.

The cause was `serv->sv_rtc_active`.  Builds with
`CONFIG_SUNRPC_SVC_RTC_KUNIT_TEST` keep it so the rtc suite can read an
exact count beside `sv_rtc_ref`'s, and it came in with `57369cfafaa9`
("sunrpc: make the svc rtc per-CPU rqst pool per-service and exact").
It was one `atomic_t`:

- written on every rtc get and put, several times a call, by every CPU
  that runs rtc work;
- in the `svc_serv` cache line that holds `sv_rtc`, `sv_rtc_ref` and
  `sv_rtc_wq`, which every call reads.

So each write pulled that line from every other CPU.  This undid the
reason `sv_rtc_ref` is a `percpu_ref`, in any kernel built with the
KUnit suites as modules, as build 573 is.

**With the mirror compiled out, the same build read 4.64 M IOPS**
(t2-r2264, t2-r2265).

## The fix

`682c0b2ade13` ("SUNRPC: count the rtc KUnit mirror per CPU, not in one
shared atomic"; `bc733abc5cc7` before the rebase that took
Co-Authored-By out).  `sv_rtc_active` becomes a per-CPU int, allocated
with `sv_rtc_ref` and only in KUnit builds.  `svc_rtc_active_read()`
sums every CPU's count, which is exact while no get or put runs (when
the suite reads it).

## Result

The two-port IOPS run after the fix, on the client at 20:48:42 to
20:49:12 (fio 3.35, io_uring, 4 KiB randread, iodepth 96, 6 jobs on each
of 4 mounts a port, 20 s after a 5 s ramp):

| port | IOPS | completion mean | p99 |
|---|---|---|---|
| a | 2,371,924 | 1121 µs | 2638 µs |
| b | 2,221,260 | 1195 µs | 2966 µs |
| **both** | **4.59 M** | | |

That is build 565's 4.56 to 4.64 M again.  The fio jobs and results are
[after-fix-twoport-a.fio](after-fix-twoport-a.fio),
[after-fix-twoport-b.fio](after-fix-twoport-b.fio),
[after-fix-twoport-a.json](after-fix-twoport-a.json) and
[after-fix-twoport-b.json](after-fix-twoport-b.json), copied from the
client's `/tmp/twoport-*`.  The run finished 11 seconds before the fix
was committed.  The record does not show which sunrpc build was loaded,
but Mike confirmed the fix ("you fixed a massive IOPS drop").

## What was lost

- **The profiles and the t2-r2264/t2-r2265 runs.**  They were written
  under `/dev/shm/zc-run-logs` (the root drive is failing) and not
  copied anywhere before the crash below; the reboot cleared them.  The
  profile's numbers above come from the fix's commit message.
- **The after-fix run's server-side record** (busy CPUs, audit, dmesg)
  for the same reason.  Only the client's fio files survive.

The tree's `CLAUDE.md` now says that run logs kept in `/dev/shm` are
copied to the client afterwards.  Doing that as soon as each run ends
would have kept these.

## What came next

Straight after this run, the rtc KUnit suite was loaded on tardis2
and oopsed it, with a NULL `xpt_ops` in a hand-built transport.  The
crash and the removal of the suite's fake transports are the
[`kunit-rtc-real`](../../kunit-rtc-real/README.md) round.
