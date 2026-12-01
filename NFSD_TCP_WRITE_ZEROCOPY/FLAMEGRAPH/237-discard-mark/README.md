# Round 237: the discard mark skipped until it is used

## Why

Round 236's profile of a READ pass on build 558 (t2-r2049): of 109.22
us of server CPU a READ, `svc_reply_tx_discard_mark` took 1.05 us on
nfsd's CPUs with `sunrpc.svc_reply_tx_discard` N.  558 carries round
205's RI prototype (the `DROP:` commits); the mark is called for every
reply and, with nothing to mark, walks each of a 256 KiB reply's 16
pages through `svc_reply_page_keepable()` and `PageChecked()` to clear
a mark nothing set.  Mike, 1 December: "yes, start round 237 for the
discard mark fix".

Looked up first: no round has measured or changed the mark's cost
with the switch off; round 205 built it and measured RI with it on.

## The change

`fbd95263895f8` ("DROP: SUNRPC: skip the discard mark until
svc_reply_tx_discard is set"), a DROP commit, since it changes the
prototype's own: a static key, enabled from the parameter's set op the
first time it is set to Y and never disabled, and the mark returns
before anything else while it is off.  Only sunrpc makes a socket read
once (`svc_tcp_tx_volatile()`, only while the parameter is Y as a
connection is accepted), so no page can carry the mark before the key
is on; once it is, the walk runs as before and a recycled page that
carries the mark still has it cleared.  First written with a bool set
at the first mark; Mike: "why use a bool rather than a jump_label?",
and the key costs nothing at all on a server that never sets it.  At
load (`modprobe sunrpc svc_reply_tx_discard=Y`) `parse_args()` runs
after `prepare_coming_module()` has registered the module's jump
entries, so the key is patched as usual.

## What it runs

[ab237.sh](ab237.sh): A, 558's sunrpc source (HEAD's `net/sunrpc` is
`origin/kernel-7.3/hs-7.3.7-18.canary`'s, no difference) built with
`build-sunrpc.sh` (4CA9; an external build never has the kernel's own
85BF); B, the same with the change (A70F); exports the same, so each
goes into `updates/` alone with `swap-sunrpc.sh`.  A B A B, each a
READ pass at `RUNTIME=55` with 8 s of the server's profile from the
load's 25th second (round 236's step): us a READ by stage and the
mark's leaf.  Then on B the WRITE pass, the READ pass and one IOPS
run, and the server put back on its own sunrpc until Mike decides.

What decides it: the mark gone from B's profile and nfsd's us a READ
down by about 1 at A's level, with the WRITE pass at 77.6 or more, the
READ pass at 81.0 (or its rerun band, as the drives allow; the rate is
theirs, not the CPU's) and IOPS at 4.5 M or so, as on 558 today.

## Results

| arm | run | READ GB/s | drives a / b, GB/s each | server us a READ (nfsd, rings) | mark, us a READ |
|---|---|---|---|---|---|
| A (4CA9) | `t2-r2050` | 81.00, PASS | 10.2 to 10.4 / 10.0 to 10.1 | 110.81 (71.90, 38.91) | 0.903 |
| B (A70F) | `t2-r2051` | 81.19, PASS | 9.9 to 10.0 / 10.3 to 10.5 | 110.01 (71.19, 38.83) | about 0.002 (6 samples on the stack, against 2233 in A) |
| A (4CA9) | `t2-r2052` | 79.90, FAIL (A, the base) | 10.1 to 10.2 / 9.8 to 10.0 | 111.29 (72.15, 39.14) | 0.912 (2230 samples on the stack) |
| B (A70F) | `t2-r2053` | 78.81, FAIL | 9.8 to 10.0 / 9.8 to 9.9 | 113.82 (74.18, 39.64) | about 0.002 (4 samples on the stack) |

**The mark is gone in both B arms, and the stage it lives in falls by
about 0.8 us a READ both times**: sunrpc (rtc, dispatch) 11.79 and
12.14 at A, 11.13 and 11.27 at B.  B's second total (113.82) is
higher than A's for other stages, none of them sunrpc's: TCP/IP send
32.50 against 30.83 to 31.55, block and NVMe 9.34 against 8.65 to
8.86, nfsd's READ and XDR 6.81 against 6.26 to 6.45, in the pass with
the slowest drives (78.81 GB/s); spread from run to run, as the four
totals (110.01 to 113.82) are.  The READ rate follows the drives in
each pass (78.81 to 81.19), not the arm.

The passes on B:

| run | pass | result |
|---|---|---|
| `t2-r2054` | WRITE | PASS, 78.98 GB/s, no drive stepped down, no new warning (558's own: 78.82) |
| `t2-r2055` | READ | FAIL, 79.48 GB/s, drives a 10.1 to 10.2, b 9.7 to 9.8, no new warning (558's own six: 78.76 to 80.94, mean 79.94) |
| `t2-r2056` | IOPS | 4.52 M (ports 2.24 / 2.28 M), p99 2.80 / 2.83 ms, no new warning (558's own: 4.61 M, p99 2.67 / 2.74) |

**The change does what it is for and costs nothing measured.**  The
mark's 0.90 us a READ is gone from both B profiles (4 to 6 samples
against about 2230), and the sunrpc stage it lives in is about 0.8 us
a READ lower in both pairs; the totals, 110.0 to 113.8 us, vary from
run to run by more than that.  WRITE passes (78.98), the READ pass
sits in 558's own spread with the drives the limit (79.48; the four
profiled passes 78.81 to 81.19 whichever arm), IOPS 4.52 M against 4.61
M in one run each: a 4 KiB READ has one page to skip, so the change
cannot move IOPS by 2%, and runs on one kernel have differed by more
(round 225: 4.48 to 4.63 M).  The host is back on 558's own sunrpc
(85BF), `updates/` empty, the audit clean; whether to keep
`fbd95263895f8` is Mike's.  B's build is kept in
`/var/tmp/zc-run-logs/sunrpc-237-mark`, its objects removed; A's,
`sunrpc-237-base`, was removed with the other unreferenced module
builds on 1 December, late (Mike: "yes, delete A and B, including
sunrpc-237-base"): 558's own sunrpc is the way back.

**Kept (Mike, 1 December: "yes, keep it, install B in updates/").**
Build 558's `updates/` holds sunrpc A70F (`A70FBFDBDE45A913DC6BF25`,
`/var/tmp/zc-run-logs/sunrpc-237-mark`), its exports 558's own, put in
with `swap-sunrpc.sh` (21:45, no client connected): `modprobe` loads it,
`svc_reply_tx_discard` N, `settled.sh apply` ending in "the settled
setting".  To go back: remove `updates/sunrpc.ko`, `depmod -a`,
`SUNRPC_KO=none ./swap-sunrpc.sh`, `settled.sh apply`.

## A profiled READ pass on A70F

Mike: "run a READ pass with profiling on A70F".  Round 236's
[prof236.sh](../236-read-profile-558/prof236.sh) unchanged, the server
on A70F from `updates/`: one READ pass, both hosts profiled at once,
against round 236's t2-r2049 on 558's own sunrpc (82.24 GB/s, server
109.22 us a READ, the mark 1.05; client 107.02).

**t2-r2057: PASS, 81.85 GB/s**, no new kernel warning, drives a 10.0
to 10.2, b 10.3 to 10.4 GB/s each.  Server 110.10 us a READ (nfsd's
CPUs 71.47, the rings 38.62) against t2-r2049's 109.22; sunrpc's stage
11.05 against 13.13, the mark 9 samples on the stack (about 0.004 us);
client 107.15 against 107.02.  The rest within the spread from run to
run (TCP/IP send 31.65 against 30.03).

**The profiled passes read higher than the plain ones** (Mike:
"profiling seems to enable much higher results for READ pass"): the
eight at `RUNTIME=55` since 1 December (t2-r2030, r2031, r2049 to
r2053, r2057) 78.81 to 82.24, mean 80.93, five at 81.0 or more; the
plain passes at `read-check.sh`'s `RUNTIME=40`, 79.88 on 558 (seven)
and 79.91 on 553 with client 559 (nine), one of sixteen at 81.0.
Every profiled pass also ran 15 s longer, and the profile covers 8 s
of the 55, so to lift a pass by 0.9 GB/s it would have to add about 6
GB/s in its window; the server has no cpuidle driver and the client
runs `idle=poll`, so perf's interrupts keep no CPU out of a deep idle.
The run's length is the likelier cause; the runs keep no READ rate by
second to show it (fio's JSON has totals only, `drives-sec.tsv`
counts writes).

## The three passes on A70F (1 December, late)

Mike: "run a WRITE, READ and IOPS pass on A70F".  Round 232's
[passes232.sh](../232-client-559/passes232.sh) unchanged, the server on
A70F from `updates/`, client 559; against round 232's three on 558's
own sunrpc (t2-r2041 to r2043: WRITE 78.82, READ 80.94, IOPS 4.61 M)
and B's in the A/B above (t2-r2054 to r2056: 78.98, 79.48, 4.52 M).
Round 238: a READ pass is fast or slow from its start with the drives'
state, which drifts over tens of minutes, so one READ pass says more
about the hour than the sunrpc.

| run | pass | on A70F | 558's own (t2-r2041 to r2043) |
|---|---|---|---|
| `t2-r2063` | WRITE | PASS, 78.87 GB/s, no drive stepped down, no new warning | 78.82 |
| `t2-r2064` | READ | RERUN, 80.97 GB/s, drives a 10.1 to 10.2, b 10.0 to 10.1, no new warning | 80.94 (RERUN) |
| `t2-r2065` | IOPS | 4.56 M (ports 2.26 / 2.29 M), p99 2.83 / 2.80 ms, no new warning | 4.61 M, p99 2.67 / 2.74 |

**A70F holds 558's three**: WRITE 78.87 against 78.82, READ 80.97
against 80.94 (both RERUN), IOPS 4.56 M against 4.61 M (B's in the A/B
4.52 M); the IOPS figures of 558's own and A70F lie within each
other's spread from run to run.  The audit clean after, sunrpc A70F.

The READ pass's rerun on A70F (Mike: "yes, run the READ pass again"):
round 232's `read232.sh` once.

| run | READ GB/s | drives a / b, GB/s each | client busy |
|---|---|---|---|
| `t2-r2066` | 80.64, RERUN | 9.7 to 9.8 / 10.4 to 10.5 | 64.0% |

Below 81.0 twice (80.97, 80.64): under the rule a regression, as 558's
own sunrpc read in the same pair (t2-r2042, r2044: 80.94, 78.76).
Port a's drives in their slow state in this one.  On A70F, READ
passes since its install read 79.70 to 82.68 (t2-r2057 to r2062,
r2064, r2066), the same spread as 558's own; the change saves nfsd's
CPU, not the drives' time.  The audit clean after.

**Kept after the passes (Mike, 1 December, late: "yes, keep A70F")**,
the READ pair below 81.0 notwithstanding: it reads as 558's own sunrpc
did in the same pair, the drives the limit.  A70F stays in build 558's
`updates/`.
