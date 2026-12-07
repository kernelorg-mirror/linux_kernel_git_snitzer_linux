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

## Result (24 November, 06:47 to 07:30)

Every run with no new kernel warning and the audit at the settled
setting.  Passes a call is the rtc stats' `runs` over `diverted`.

| run | sunrpc | M IOPS (ports) | p99 ms a; b | server us a READ | client us a READ | passes a call | replies a batch | budget_exhausted |
|---|---|---|---|---|---|---|---|---|
| t2-r1577 | FC56 | 3.95 (1.99 / 1.97) | 2.83; 2.93 | 12.48 | 10.21 | 0.27 | 3.98 | 273 k |
| t2-r1578 | BEBF | 3.85 (1.95 / 1.90) | 2.87; 2.97 | 12.80 | 10.35 | 1.01 | 2.84 | 16 k |
| t2-r1579 | FC56 | 3.89 (1.91 / 1.98) | 3.06; 2.77 | 12.50 | 10.24 | 0.27 | 3.97 | 293 k |
| t2-r1580 | BEBF | 3.87 (1.94 / 1.93) | 2.90; 2.93 | 12.57 | 10.42 | 1.01 | 2.79 | 20 k |
| t2-r1581 | FC56 | 3.96 (1.96 / 2.00) | 2.90; 2.93 | 12.28 | 10.18 | 0.27 | 3.98 | 291 k |
| t2-r1582 | BEBF | 3.85 (1.96 / 1.89) | 2.83; 2.97 | 12.63 | 10.35 | 1.01 | 2.91 | 16 k |

- **FC56: 3.93 M IOPS at 12.42 us a READ; BEBF: 3.86 M at 12.67.**
  +2.0% IOPS and 0.25 us less of the server's CPU a READ, every FC56
  run below every BEBF run in us a READ, and the client's CPU a READ
  down 0.16 us as well.  The p99 is unchanged.
- **The pass takes 3.7 calls** (0.27 passes a call, the budget being
  4).  In t2-r1577's profile `queue_work_on()` under
  `svc_xprt_received()` is gone (1.32% of nfsd's samples in t2-r1576)
  and `worker_thread()`'s pool lock falls from 1.43% to 0.78%.
- **Replies go out 4 to a batch instead of 2.8**, and a pass ends with
  replies over the send budget (8) 18 times as often (about 1% of
  passes); those go out on the next pass.

**The passes on FC56:** WRITE t2-r1583 **PASS, 77.99 GB/s**, no drive
stepped down; READ t2-r1584 **PASS, 82.60 GB/s**; no new kernel
warning.  Against BEBF on the same boot: 77.94 and 82.43 (round 183).

FC56 stays in build 550's `updates/` (`…/sunrpc-183-again/stackB`:
round 182's stack with sunrpc FC56) until Mike decides; BEBF's is
`/var/tmp/zc-run-logs/svcstack-550-182/stack`.  Not yet run: the
svc_rtc KUnit suite on FC56, and a case for the loop in it.

**Kept (Mike, 24 November: "keep FC56, write the KUnit case and run
the suite").**  FC56 stays in build 550's `updates/`; AGENTS.md's
`updates/` paragraph says so.

## The KUnit case and the suite

`bb406d8381455` ("SUNRPC: test an rtc pass taking the next call in the
svc_rtc suite"): the e2e fixture's receive leaves `XPT_DATA` set while
calls are queued behind the one it returns, and
`rtc_e2e_pass_takes_next` queues six: two passes (four, then two),
every call on the fast path and every reply sent, nothing left
pinned, busy or marked.  It sizes the pool to the budget, since a
call's rqst is held until the pass sends its reply.  Built with
`build-sunrpc.sh` into `/var/tmp/zc-run-logs/sunrpc-184-kunit`
(`svc_rtc_kunit.ko` `5177932C54AC077170DF476`; its `sunrpc.ko` is
FC56, the same exports) with no warning.

[kunit-svcrtc.sh](kunit-svcrtc.sh): round 182's run of the suite, on
the running FC56 with no swap: 47 cases.  Its record is
`/var/tmp/zc-run-logs/kunit-svcrtc-184/`; the plan for a crash is
`HANDOFF-kunit-all.md`.

**The suite on FC56 (24 November, 12:24): 46 of 47.**  No kernel
warning, and the audit at the settled setting after it.
`rtc_e2e_pass_takes_next` passes; **`rtc_real_send_full_resumed`
fails** (it passed on BEBF at 03:31): with `svc_rtc_send_max` at one
byte, `send_full` never trips (delta 0), 64 of the 128 calls are
answered on the work item instead of 128, and 64 go to the thread as
`SVC_RTC_FB_POOL_EMPTY`.  The case is right and FC56 is not:

- The bound counts the socket's send queue and the replies parked
  calls promised (`svc_rtc_held()`).  A synchronous call's reply waits
  on the connection's FIFO until the pass drains it at its end, so a
  pass that loops takes up to three more calls with that reply neither
  sent nor counted.  Between two passes it had been sent.
- Its rqst is held until that drain too, so with the pool at one rqst
  a thread, the calls the loop takes after it find the pool empty.
- In production READs park and count, so the A/B did not show it; but
  the replies the loop's completions queue wait unsent and uncounted
  the same way, up to about 4 MiB past a 1.5 MiB bound at 1 MiB READs.

The fix proposed: drain the sends before the loop takes the next call,
as the pass between used to, so a looping pass does what a run of
single-call passes did, in the same order, without the work item's
requeue.  Replies would go out about 2.8 to a batch again, so the gain
is to be measured again against BEBF.

## The fix, and its A/B

`79b7fb0f81bb3` (on `kernel-7.3/canary.pre-drop-drain` only, see
"Rebased" below; "SUNRPC: Send an rtc pass's replies before it takes
the next call", `Fixes:` `ab9210f950605`), Mike: "Fix, then A/B" and
"have the A/B be 2+2 not 3+3".  `sunrpc.ko` DD0C
(`DD0C557FD6731C2D39E3B9C`, `build-sunrpc.sh` into
`/var/tmp/zc-run-logs/sunrpc-184-drain`, no warning, exports BEBF's;
the stack `…/sunrpc-184-drain/stackC`).

[ab-drain.sh](ab-drain.sh): DD0C into `updates/`, the suite on it
(47 cases; the A/B runs only on 47 of 47 and no kernel warning), then
t2-r1585 DD0C, r1586 BEBF, r1587 DD0C, r1588 BEBF, and on DD0C the
WRITE pass (t2-r1589) and the READ pass (t2-r1590).

**The suite on DD0C (24 November, 13:50): 47 of 47**, with
`rtc_real_send_full_resumed` and `rtc_e2e_pass_takes_next` passing.
One kernel warning, not the NFS path: `xemi_tx_poll ... exceeded
budget in poll` (`net/core/netpoll.c:151`), `xsl_emi` on `enaxsl1i0`
as netconsole sent `settled.sh`'s lines from `step.sh`, as in round
106.  ab-drain.sh stopped on it before the A/B, and its summary showed
FC56's 46 of 47 beside DD0C's: kunit-svcrtc.sh read `dmesg` from the
first run's first step.  It now reads from the last one's and prints
each warning's line; ab-drain.sh takes `SUITE=skip` to run the A/B and
the passes alone, as it did next.

**DD0C's A/B, stopped after two runs (Mike: "a drop to 3.82M is not
acceptable"; "stop the outer loop"):** t2-r1585 DD0C 3.82 M IOPS
(1.97 / 1.85) at 12.57 us a READ, 0.29 passes a call, 3.20 replies a
batch; t2-r1586 BEBF 3.87 M (1.94 / 1.93).  ab-drain.sh was stopped
after r1586, before its next swap; the host is on BEBF at the settled
setting.

## What FC56's rate came from, and the correct loop

DD0C kept the requeue's saving (0.29 passes a call against FC56's
0.27) and lost the rate, so the requeue alone does not carry it.  What
DD0C gave up is the one drain a pass: FC56's replies went out 4.0 to a
batch, DD0C's 3.2, BEBF's 2.8 (one `xpt_mutex` hold and one sendmsg a
batch, as round 172 found).

The flaw the suite found never touches the rig: every READ the work
item serves is asynchronous (t2-r1577: `async_submitted` 98,997,340,
`fast_completed` the same), and a parked call's promise
(`parked_bytes`) stands until its rqst is released, after its reply is
sent.  So FC56 honoured the send bound for every call the rig ran;
only a synchronous call's reply went uncounted, and only a synchronous
call holds its rqst through the loop.  The correct loop keeps FC56's
one drain a pass and mends those two:

- `fc0008b46d0f3`: DD0C's drain before each call reverted.
- `321a5acb13cb9` ("SUNRPC: Count a synchronous rtc reply against the
  send bound"): `svc_rtc_queue_reply()` promises a reply that has no
  park's promise, given back at the rqst's release as a parked one's.
- `f6abd18635a83` ("SUNRPC: Send an rtc pass's replies when the rqst
  pool runs empty"): a pass that finds the pool empty with replies of
  its own queued sends them and looks again before handing the call to
  a thread.

Neither path runs on the rig's READs.  `sunrpc.ko` 3767
(`37670ED6708B44455DA35C3`, `build-sunrpc.sh` into
`/var/tmp/zc-run-logs/sunrpc-184-count`, no warning, exports BEBF's;
the stack `…/sunrpc-184-count/stackE`).

[ab-count.sh](ab-count.sh): 3767 into `updates/`, the suite (47 of 47
or no A/B; only `xsl_emi`'s netconsole warning allowed), then
t2-r1591 3767, r1592 BEBF, r1593 3767, r1594 BEBF, and on 3767 the
WRITE pass (t2-r1595) and the READ pass (t2-r1596).

## Result of 3767 (24 November, 14:05 to 14:36)

**The suite: 47 of 47**, no kernel warning (`rtc_real_send_full_resumed`
and `rtc_e2e_pass_takes_next` among them).

| run | sunrpc | M IOPS (ports) | p99 ms a; b | server us a READ | client us a READ | passes a call | replies a batch |
|---|---|---|---|---|---|---|---|
| t2-r1591 | 3767 | 4.08 (2.06 / 2.02) | 2.87; 2.87 | 11.92 | 10.12 | 0.27 | 3.98 |
| t2-r1592 | BEBF | 3.79 (1.92 / 1.87) | 2.90; 3.03 | 12.83 | 10.39 | 1.01 | 2.71 |
| t2-r1593 | 3767 | 3.94 (1.97 / 1.98) | 2.93; 2.83 | 12.35 | 10.23 | 0.27 | 3.99 |
| t2-r1594 | BEBF | 3.84 (1.90 / 1.94) | 2.90; 2.90 | 12.67 | 10.38 | 1.01 | 2.75 |

- **3767: 4.01 M IOPS at 12.14 us a READ; BEBF: 3.82 M at 12.75**
  (+5.1%, 0.61 us less).  FC56's three runs that morning: 3.93 M at
  12.42.  The pass takes 3.7 calls and sends 4.0 replies a batch, as
  FC56's did; every run with no new kernel warning.
- **The passes on 3767:** WRITE t2-r1595 **PASS, 77.67 GB/s**, no drive
  stepped down (77.94 on BEBF and 77.99 on FC56 the same day: within
  0.1 of the mark, worth a second pass); READ t2-r1596 **PASS, 82.51
  GB/s**, each drive 10.2 to 10.4, rings 21 and 22%, nfsd 25%.
- 3767 is in build 550's `updates/` (`…/sunrpc-184-count/stackE`) and
  running, at the settled setting.

**Found beside it, not from this round:** every READ pass today logged
`xdr_buf_to_bvec: bio_vec array overflow` once (a `pr_warn_once`, so
once a sunrpc load): t2-r1573 on BEBF (1174 s), t2-r1584 on FC56
(5360 s), t2-r1596 on 3767 (30936 s).  Some reply did not fit its bvec
array and `xdr_buf_to_bvec()` returned `-ESERVERFAULT` for it.  The
passes count only `WARNING:`, `BUG:` and `Oops`, so none counted it.
Not yet looked into.

**Kept (Mike, 24 November: "keep 3767, run another WRITE pass, then
look into the bvec overflow").**  Next: a second WRITE pass on 3767,
t2-r1597.

**The second WRITE pass on 3767:** t2-r1597 **PASS, 77.71 GB/s**, no
drive stepped down, no new kernel warning.  Both of 3767's WRITE
passes (77.67, 77.71) clear the mark, about 0.25 below the day's 77.94
(BEBF) and 77.99 (FC56).

## The bvec overflow (24 November, 14:46 to 14:56)

Two READ passes on 3767 under bpftrace, diagnostic only: t2-r1598
(82.44 GB/s) and t2-r1599 (82.21).  The first one's filter,
`(int64)retval == -526`, matched nothing: on arm64 an `int` return is
not sign-extended in the register.  The second's,
`(int32)retval < 0`, over t2-r1599 (`/var/tmp/zc-run-logs/bvec-overflow-1599/`):

- 21.36 M calls of `xdr_buf_to_bvec()`; **9,089 returned
  `-ESERVERFAULT`, every one from `svc_tcp_sendto_batch()`**
  (← `svc_rtc_send_batch()` ← `svc_rtc_drain_sends()`).
- Entries a call: 3.40 M under 4, 15.69 M of 16 to 19 (the READs' 256
  KiB replies: head, 16 pages of 16 KiB, tail), 2.27 M of 68 to 75
  (the 1 MiB WRITEs laying out the pass's files, nfsd's
  `rq_maxbvecs`).

The batch packs replies into `sk_bvec` (`cap = sk_maxpages + 1`, about
69 entries at `sv_max_mesg` 1 MiB and 16 KiB pages) and checks before
each reply only that its record marker fits (`nvec + 1 >= cap`).  A
fourth 256 KiB reply (19 entries with its marker) does not, so
`xdr_buf_to_bvec()` fails, `pr_warn_once()`s and returns
`-ESERVERFAULT`; the batch takes that as full and sends the rest one
by one.  So no reply is lost and the cost is small (9,089 failed
conversions in a 40 s pass), but **the once-a-load warning is spent on
a batch that is merely full**, and a real overflow anywhere else
(nfsd's WRITE path, `svc_tcp_sendmsg()`) would then never be reported.
It is in every sunrpc since the batch came in, BEBF included.

### The fix (Mike: "yes, make the fix and run the passes")

`7d444f443f831` ("SUNRPC: Do not warn when an rtc reply batch is
full", `Fixes:` `a6022be2bd99a`): `xdr_buf_to_bvec_nowarn()` returns
`-ENOSPC` when the xdr_buf does not fit, `xdr_buf_to_bvec()` keeps the
warning and `-ESERVERFAULT` around it for every other caller, and the
batch calls the former.  Not exported (svcsock.c and xdr.c are both
sunrpc), so `sunrpc.ko` EF5C (`EF5C4F276ACB7ADF5A4CCA3`,
`build-sunrpc.sh` into `/var/tmp/zc-run-logs/sunrpc-184-bvec`, no
warning) has BEBF's exports; the stack `…/sunrpc-184-bvec/stackF`.
No KUnit case yet.

[passes-bvec.sh](passes-bvec.sh): EF5C into `updates/`, the WRITE pass
(t2-r1600) and the READ pass (t2-r1601), then `dmesg` since the swap
for the overflow line.

**The passes on EF5C (24 November, 15:03 to 15:11):** WRITE t2-r1600
**PASS, 77.81 GB/s**, no drive stepped down; READ t2-r1601 **PASS,
82.55 GB/s**, each drive 10.2 to 10.4, rings 23 and 22%, nfsd 26%; no
new kernel warning, and **no `bio_vec array overflow` line since the
swap** (every READ pass before it, on BEBF, FC56 and 3767, logged one).
EF5C is running and in build 550's `updates/`
(`…/sunrpc-184-bvec/stackF`), at the settled setting, until Mike
decides.

**Kept (Mike, 24 November: "keep EF5C and run 2 IOPS runs").**  Next:
t2-r1602 and r1603, round 175's profile-place.sh at settled-iops on
EF5C.

**EF5C's IOPS (24 November, 15:15 to 15:25)**, no new kernel warning,
the audit at the settled setting:

| run | sunrpc | M IOPS (ports) | p99 ms a; b | server us a READ | client us a READ | passes a call | replies a batch |
|---|---|---|---|---|---|---|---|
| t2-r1602 | EF5C | 4.04 (1.99 / 2.05) | 3.06; 2.77 | 12.04 | 10.22 | 0.28 | 3.95 |
| t2-r1603 | EF5C | 3.96 (2.05 / 1.91) | 2.90; 3.33 | 12.12 | 10.30 | 0.28 | 3.95 |

**4.00 M IOPS at 12.08 us a READ**, as 3767's 4.01 M at 12.14: the
batch's fix leaves the rate as it was.

## Rebased: the drain and its revert dropped

Mike, 24 November: "rebase so that the Fixes commit 79b7fb0f81bb that
was later reverted isn't in the change history, then run the svc_rtc
suite on EF5C".  `79b7fb0f81bb3` (DD0C's drain before each call) and
its revert `fc0008b46d0f3` are dropped from the branch; the tip before
is kept as `kernel-7.3/canary.pre-drop-drain`, the only place those
two are now.  The tree is byte for byte the old tip's (`git diff`
empty), so the commits after were replayed without change; their
SHAs on the branch now:

| before | after | commit |
|---|---|---|
| `63cda820f6ded` | `321a5acb13cb9` | SUNRPC: Count a synchronous rtc reply against the send bound |
| `accce612fd649` | `f6abd18635a83` | SUNRPC: Send an rtc pass's replies when the rqst pool runs empty |
| `22b8071260a85` | `7d444f443f831` | SUNRPC: Do not warn when an rtc reply batch is full |

This README, `ab-count.sh`, `passes-bvec.sh` and AGENTS.md name the
new SHAs; DD0C's account above and `ab-drain.sh` still name
`79b7fb0f81bb3`, which is on the kept tip only.  sunrpc built from
the rebased tip with `build-sunrpc.sh` into
`/var/tmp/zc-run-logs/sunrpc-184-rebase` is EF5C again
(`EF5C4F276ACB7ADF5A4CCA3`; srcversion hashes the source, not the
history), its suite module `5177932C54AC077170DF476` as before.

**The svc_rtc suite on it: 47 of 47 (24 November, 16:27)**,
`kunit-svcrtc.sh` with `LD=/var/tmp/zc-run-logs/kunit-svcrtc-184-ef5c`,
`SR=/var/tmp/zc-run-logs/sunrpc-184-rebase/sunrpc` and
`BSV=EF5C4F276ACB7ADF5A4CCA3` (record
`/var/tmp/zc-run-logs/kunit-svcrtc-184-ef5c.out`), EF5C running and in
`updates/`, the tree at `578692d2de4e0`: `rtc_e2e_pass_takes_next`
and `rtc_real_send_full_resumed` pass, no kernel warning since the
first step, and the audit back at the settled setting after.

## Every KUnit suite on EF5C (24 November)

Mike: "run all the Kunit test-suites, then do a profile run to pick the
next round's focus".  [kunit-all.sh](kunit-all.sh) is round 175's,
with this round's builds: sunrpc's seven suites from the rebased tip
(`/var/tmp/zc-run-logs/sunrpc-184-rebase/sunrpc`, EF5C, the running
sunrpc), `svc_reply_recycle_kunit` among them (round 178, not in round
175's run); `nfsd_bvec_kunit` and `nfsd4_bvec_kunit` from round 182's
stack build (`svcstack-550-182/nfsd`, against nfsd 3B32; `fs/nfsd`
has not changed since); nfsd 3B32's two linked suites, one load each;
build 550's `overlong_symbol_kunit`, `rx_loan_kunit`,
`dio_nowait_kunit` and `localio_cpu_kunit`; `svc_rtc_kunit` last,
sunrpc's rtc settings at their defaults first.  Then stackF (the same
files as `updates/`) put back and `settled.sh apply`.  The record is
`/var/tmp/zc-run-logs/kunit-all-184/`; a crash or failure is handled
as `HANDOFF-kunit-all.md` says.  Round 175's run (22 November) is the
one to set it beside: `sunrpc-svcsock-rx` 92 pass, 21 fail and 34 skip
(nearly all `svcsock_rx_region_*`, not yet read) and
`nfsd4-receive-bvec` 9 and 1 (`nfsd4_q35_session_replay_test`), every
other suite passing.

**Ran 24 November, 16:31 to 16:32: no kernel warning since the first
step, the host back at the settled setting, and no failure that round
175's run did not have.**  Tree `a040bd738fe92`, sunrpc EF5C, nfsd
3B32; the record is `/var/tmp/zc-run-logs/kunit-all-184/` and
`kunit-all-184.out`.

| suite | pass | fail | skip |
|---|---|---|---|
| `sunrpc-xdr-bvec` | 10 | 0 | 0 |
| `sunrpc_cache` | 3 | 0 | 0 |
| `svcauth_unix_borrow` | 12 | 0 | 0 |
| `overlong-symbol` | 1 | 0 | 0 |
| `rx_loan` | 36 | 0 | 25 |
| `iomap-dio-nowait` | 14 | 0 | 0 |
| `nfs-localio-completion-cpu` | 7 | 0 | 0 |
| `nfs-localio-copies` | 20 | 0 | 0 |
| `nfsd-receive-bvec` | 18 | 0 | 0 |
| `nfsd4-receive-bvec` | 9 | 1 | 0 |
| `sunrpc-svc-pool` | 28 | 0 | 0 |
| `sunrpc-svcauth-modref` | 2 | 0 | 0 |
| `sunrpc-svcsock-rx` | 170 | 21 | 34 |
| `sunrpc_reply_recycle` | 9 | 0 | 0 |
| `sunrpc-nfsd-export-borrow` | 46 | 0 | 0 |
| `sunrpc-nfsd-rtc` | 29 | 0 | 0 |
| `sunrpc_svc_rtc` | 47 | 0 | 0 |

`nfsd4-receive-bvec`'s failure is `nfsd4_q35_session_replay_test`, as
on 22 November.  `sunrpc-svcsock-rx`'s 21 are the same cases as then
(95, 96, 98 to 100, 104 to 116, 118, 130 and 144; 78 cases more pass
now, the suite has grown from 147 to 225): nearly all
`svcsock_rx_region_*`, the first at `svcsock_kunit.c:6827`, `Expected
svcsock_region_credit(test, r) == 4`.  They are still not read; none
is in the rtc loop or the reply batch this round changed.
`rx_loan`'s skips need the region, which the running xeu holds.

Next: the profile run, t2-r1604, `profile-place.sh` at settled-iops
with `RTC_SNAP=1`, as round 183's t2-r1576.

## The profile run on EF5C: choosing round 185 (24 November)

t2-r1604, `profile-place.sh 1604 1` at settled-iops with `RTC_SNAP=1`
(16:33 to 16:38): **3.93 M IOPS (1.96 / 1.98), 12.38 us of the
server's CPU and 10.26 of the client's a READ**, p99 2.97 ms on both
ports, no new kernel warning, the audit at the settled setting after.
Server busy 76% (busiest CPU 100%), client 84%.  In the 8 s window:
nfsd's CPUs 10.90 us a READ from samples, the rings 2.30, all 13.19
(t2-r1576, round 183's profile on BEBF: 11.01, 2.33, 13.34).

By stage, us a READ, t2-r1576 (BEBF) to t2-r1604 (EF5C):

| stage | r1576 | r1604 | change |
|---|---|---|---|
| TCP/IP send | 1.58 | 1.42 | -0.16 |
| workqueue | 0.24 | 0.11 | -0.13 |
| skb and page free | 0.79 | 0.70 | -0.09 |
| sunrpc (rtc, dispatch) | 1.28 | 1.40 | +0.12 |
| nfsd READ and XDR | 1.24 | 1.33 | +0.09 |
| every other stage | | | within 0.04 |

Round 184's loop shows as planned: the work item's requeue and a
`tcp_sendmsg()` a call are what fell (`worker_thread` -0.14 us,
`svc_tcp_sendto_batch` -0.09, `tcp_v4_rcv` -0.14), and the pass now
holds the calls it took.

The rtc counters (`conn/rtc_stats.delta`):

| run | calls a pass | replies a batch | to a thread (undiverted) | budget_exhausted, of passes |
|---|---|---|---|---|
| t2-r1576 (BEBF) | 0.99 | 2.76 | 6.2% | 0.01% |
| t2-r1602 (EF5C) | 3.60 | 3.95 | 6.0% | 1.39% |
| t2-r1603 (EF5C) | 3.56 | 3.95 | 6.0% | 1.36% |
| t2-r1604 (EF5C) | 3.67 | 3.96 | 6.1% | 1.19% |

**The receive budget binds.**  `SVC_RTC_RECV_BUDGET` is 4, and a pass
takes 3.67 calls on average, so most passes stop at the budget with the
connection's next call already there (the mark is kicked as the pass's
last step).  The batch, the gain's carrier, is capped at the same
four: 3.96 replies a batch.  A 4 KiB reply takes a few of the batch's
~69 bvec entries, so the batch itself has room for many more; a
256 KiB reply fills it at three, and a full batch is now sent without
a warning (`7d444f443f831`).

Other candidates, smaller or worked before:

- **Calls sent to a thread, 6% of every run's**, before and after the
  loop: `SVC_RTC_THREAD_CALLS` set by a call the hook does not serve
  sends the connection's calls to a thread until a thread receives one
  it would.  Which calls set it in a pure 4 KiB randread is not known.
- XFS's two rwsems, `down_read_trylock` and `__up_read` from
  `xfs_file_dio_read()` and `xfs_read_iomap_begin()`: about 0.40 us a
  READ (round 175 took the ILI lock away and left these).
- `ktime_get()` for block I/O accounting (`blk_account_io_start`,
  `blk_mq_start_request`): about 0.095 us.
- The qdisc's lock in `__dev_xmit_skb()`: about 0.07 us.

**Proposed round 185: the receive budget.**  An A/B of
`SVC_RTC_RECV_BUDGET` 4 against 8 and 16, as sunrpc builds with
nothing else changed, IOPS 2+2 each with the rtc counters, then the
WRITE and READ passes on the one kept and the svc_rtc suite.  A second
choice: find which calls send 6% to threads.
