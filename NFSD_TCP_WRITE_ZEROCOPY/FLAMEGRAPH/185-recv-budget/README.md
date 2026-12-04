# Round 185: the rtc pass's receive budget

Mike, 24 November: "start round 185 with the receive budget A/B, 2+2",
from round 184's profile run t2-r1604 (EF5C, 3.93 M IOPS, 12.38 us of
the server's CPU a READ): a pass takes 3.67 calls of its budget of
four (`SVC_RTC_RECV_BUDGET`, `net/sunrpc/svc_xprt.c`), and the reply
batch, which carried round 184's gain, is held to the same four (3.96
replies a batch).  See "The profile run on EF5C: choosing round 185"
at the end of `../184-recv-again/README.md`.

The budget is a `#define`, not a parameter.  Asked whether it should
be one, Mike: "I hear you, less is more.  But its also hard to predict
one size-fits-all.  Anyway, run the A/B with the two builds".

## The builds

From the tip (`9f79e3ecdd1f8`, the tree's own sunrpc EF5C's source),
`build-sunrpc.sh` with only the `#define` changed in the tree for the
build and put back after (no commit):

| stack | budget | sunrpc | build |
|---|---|---|---|
| F | 4 | `EF5C4F276ACB7ADF5A4CCA3` | `/var/tmp/zc-run-logs/sunrpc-184-bvec/stackF` |
| G | 8 | `C48057F7887A1B2D085200A` | `/var/tmp/zc-run-logs/sunrpc-185-budget8/stack` |
| H | 16 | `2F652B298E172EE79DACAE5` | `/var/tmp/zc-run-logs/sunrpc-185-budget16/stack` |

G's and H's exports are EF5C's (`Module.symvers` the same), and each
stack is stackF with that one `sunrpc.ko`.  No warning but the
compiler notice every build gives.

## The A/B

[ab-budget.sh](ab-budget.sh): two runs each, in turns, t2-r1605 G,
r1606 F, r1607 H, r1608 G, r1609 F, r1610 H, each `profile-place.sh`
at settled-iops with `RTC_SNAP=1`; F put back after.  The svc_rtc
suite does not run on G or H (`rtc_e2e_pass_takes_next` counts passes
for a budget of 4); the build kept gets the suite, with the case's
budget matched, and the WRITE and READ passes.

## The runs (24 November, 16:51 to 17:12): the budget stays at 4

**Stopped after four runs (Mike: "ok, so clearly budget of 4 is best,
please stop").**  t2-r1609 (F) had started its load at 17:12 and was
stopped in it: its directory has no result.  t2-r1610 did not run.
The host was then put back with `settled.sh apply` (the stopped run
left settled-iops's values: 768 threads, `pool_mode` percpu, the
sysctls, the drives' coalescing), and EF5C is running and in
`updates/`; the client has no fio and no NFS mount.

| run | stack | budget | M IOPS (ports) | p99 ms a; b | server us a READ | calls a pass | budget_exhausted, of passes |
|---|---|---|---|---|---|---|---|
| t2-r1605 | G | 8 | 3.71 (1.87 / 1.84) | 2.83; 2.87 | 13.28 | 7.56 | 59.9% |
| t2-r1606 | F | 4 | 3.98 (1.98 / 2.00) | 2.90; 2.83 | 12.22 | 3.6 | 1.2% |
| t2-r1607 | H | 16 | 3.59 (1.73 / 1.86) | 3.85; 3.46 | 13.37 | 6.91 | 62.9% |
| t2-r1608 | G | 8 | 3.71 (1.85 / 1.86) | 2.87; 2.90 | 13.28 | 7.57 | 59% |

No new kernel warning in any.  G's two runs agree to 0.01 M; F is
EF5C's 3.93 to 4.04 again.

**Why larger loses: the L2.**  nfsd's CPUs, from each run's 8 s of
`perf stat`:

| run | budget | IPC | L2 refills a READ | LLC read misses a READ | memory-stalled |
|---|---|---|---|---|---|
| t2-r1604 (round 184) | 4 | 1.194 | 351 | 125 | 29.4% |
| t2-r1606 | 4 | 1.206 | 350 | 121 | 28.2% |
| t2-r1605 | 8 | 1.090 | 476 | 174 | 35.9% |
| t2-r1608 | 8 | 1.090 | 467 | 172 | 35.4% |
| t2-r1607 | 16 | 1.079 | 463 | 225 | 36.3% |

A pass that takes 8 or 16 calls before it sends holds that many calls'
rqsts, pages and replies at once, and each call's working set no
longer stays in the L2: every per-call function costs more
(`svc_process_common`, `nfsd_fh_borrow`, `nfsd_exp_borrow`,
`nfsd_setuser`, `nfsd_set_fh_dentry`, each +0.03 to +0.10 us a READ
against t2-r1604).  The bigger batch does what it was for (TCP/IP send
1.42 us a READ at 4, 1.08 at 8, 1.14 at 16; the workqueue 0.11, 0.05,
0.07), but the misses cost more than that saves.  By stage, us a READ
at 4 / 8 / 16: sunrpc (rtc, dispatch) 1.40 / 2.18 / 1.76, nfsd READ
and XDR 1.33 / 1.51 / 1.54, softirq (other) 1.22 / 1.39 / 1.39.

Two further costs, each in one arm only:

- At 8, the pass's rqsts come from the pool's shared queue: in
  `svc_rtc_pool_get()`, 0.62 us a READ (0.077 at 4), 0.25 of it
  waiting on the lock in `__lwq_dequeue()`; the CPU's own free list
  runs out with eight calls held.  At 16 it is 0.125, with no wait.
- At 16, the scheduler: 0.24 us a READ (`finish_task_switch` 0.14),
  the long passes switched out.

`budget_exhausted` is the drain's own budget, `SVC_RTC_SEND_BUDGET`
(8, `include/linux/sunrpc/svc_xprt.h`): at 8 and 16 a pass's own
calls plus the READs completed meanwhile exceed it, and the pass
kicks itself again.  That was not raised with the receive budget, but
it would not have rescued them: the loss is in the calls' path, not in
the passes (the workqueue stage fell).

**Kept: `SVC_RTC_RECV_BUDGET` 4, as committed; G and H are not
kept.**  Their builds stay in `/var/tmp/zc-run-logs/sunrpc-185-budget8`
and `…-budget16`.

## Which calls go to threads: almost none (24 November, 17:15 to 18:57)

Mike: "look into which calls send 6% to threads".  **The 6% is not
the READ load's.**  `undiverted` (enqueues sent to a thread because
the connection carries `SVC_RTC_THREAD_CALLS`) is sunrpc's own
per-CPU counter, which nfsd's restart at the IOPS setting does not
clear, and the rig's `rtc_stats.delta` spans the whole run, from
before the setting is applied to after the load.  In t2-r1604's
snapshots during the load it does not move:

| snapshot (load's second) | diverted | undiverted |
|---|---|---|
| s4 | 10358058 | 6559706 |
| s8 | 26087215 | 6559706 |
| s12 | 42187389 | 6559706 |
| s16 | 63583071 | 6559706 |

The 6.5 M a run come before the load: each IOPS run first fills its
files with fio writes (`run/fill-a.fio`, `rw=write`, 8 MiB blocks, 6
jobs a port), the hook serves only READs, so every WRITE marks its
connection (`fallback_not_fast`) and the fill's enqueues go to
threads, as they should.

What does go to threads during the load, from three traces of 8 s
each at 3.9 M IOPS ([thread-calls.sh](thread-calls.sh), `BT=` names
the script):

- t2-r1613 ([thread-calls.bt](thread-calls.bt)): nfsd threads
  dispatched **757 calls in 8 s**, about 0.002% of 31 M READs: NFSv3
  READ 605, GETATTR 96, ACCESS 56.  The GETATTRs and ACCESSes are what
  mark a connection; a thread's next READ clears the mark
  (`svc_rtc_note_call()` saw 284 calls on marked connections, 130 of
  them READs).  The other ~475 READs are the rtc attempts handed off
  (`fallback_pool_empty`, `file_miss`, `conn_full`: about 500 a run).
- t2-r1615 ([undiverted-inc.bt](undiverted-inc.bt), a probe on the
  increment itself, `svc_rtc_should_divert+0x98` in EF5C, no struct
  read): **383 undiverted enqueues in 8 s** of 34.8 M calls to
  `svc_rtc_should_divert()`, 210 of them from a thread's own receive
  (`svc_xprt_received()`), the rest from `svc_data_ready()`; 720
  transports queued for threads (`svc_pool_enqueue_xprt()`), 673
  handled by them.
- Every profile since round 182: nfsd threads take 0.000 us of CPU a
  READ, woken 16 times a second.

So nothing is to be gained here: the work item already serves every
call of the load but about 95 a second.  The "to a thread" column in
round 184's table of the rtc counters is the fill's, not the load's.
t2-r1611 and r1612 traced outside their loads (the wait was on the
wrong marker, then on the wrong path), so they show nothing;
t2-r1611 to r1615 are 3.83 to 3.97 M IOPS with the probes on.
