# FLAMEGRAPH round 181: the slow READ passes

Mike, 23 November: "keep 5C3E, then profile the [slow] READ passes",
then "yes, write the profiled READ pass and run it".

Some READ passes run 1 to 3 GB/s slow, on any sunrpc: t2-r1508
(80.15, round 179), t2-r1526 (79.66) and t2-r1529 (81.39, round 180),
against 82.2 to 82.5 for the rest.  In a slow pass all eight drives
slow by the same share (t2-r1526: 12.29 to 12.35 a drive in twoport's
units, against 12.78 to 12.92 in t2-r1527), on both ports at once, and
the rings run 3 to 8 points busier while sending less; nfsd's CPUs are
25 to 27% busy in every pass, and the client's retransmits do not
follow.  Drives that slowed on their own would not keep in step, so
what feeds them is looked at first.

[readprof.sh](readprof.sh) runs `read-check.sh` with twoport's
`PROFILE=1` (`RUNTIME=55`) and a per-second sampler of each drive's
reads, sectors and reads in flight and each ring CPU's softirq ticks,
from t2-r1531, until it has one pass under 81.8 GB/s and one at 82.2 or
more (at most five).  sunrpc 5C3E, nfsd 3B32, the settled setting.
These are not passes of record: the profile costs some of the rate,
and they are only compared with each other.

## The first three profiled passes, and the boot

t2-r1531 (full: each drive 12.83 to 12.95 in twoport's units over the
window, rings 25 and 26%), t2-r1532 (slow: 12.47 to 12.53, rings 29
and 30%) and t2-r1533 (slow: 12.03 to 12.07, rings 31 and 32%).  The
fio totals of profiled passes are lower for the profile (81.76, 79.72,
77.27): the drives' window tells full from slow.

- The rings' CPUs in t2-r1532 against r1531, 8 s of `perf stat`: cycles
  +10%, instructions +15%, LLC read misses -6%; `__fq_codel_dequeue`
  1.79 to 2.54%, `arch_counter_get_cntpct` 1.01 to 1.40%, the list
  adds and deletes up, `default_idle_call` 19.6 to 16.3%.  More code
  run in the transmit qdisc, not more stalls.
- Each second (samples.tsv): the drives' reads in flight 92 a second on
  average in r1531 and 83 in r1532, its rings' softirq ticks 379 and
  460, r1532's rising through the run (411 to 525) as its rate fell
  (81.0 to 78.9): the drives were fed less.
- The fq_codel queues drop nothing and mark nothing, but have requeued
  10 to 11 M packets each since boot (the driver's transmit ring
  full); r1533 requeued 1.9 M on port a and 3.4 M on port b.
- **The slow passes and the busier rings began on this boot.**  READ
  passes from 20 to 22 November read 82.40 to 83.28 GB/s with rings 17
  to 21% and drives to 10.4 and 10.5; this boot's full ones 82.15 to
  82.52 with rings 21 to 26% and drives to 10.3, and the slow ones
  from 20:34 on 23 November, the last ones the worst.  This boot is
  also the first with round 178's recycle at 1024 (7874 pages held,
  1.02 G reused), and none of its READ passes ran with it off.

[ab-recycle-read.sh](ab-recycle-read.sh), after readprof.sh's last
pass: READ passes at `svc_reply_recycle` 0, 1024, 0, 1024 (t2-r1536 to
r1539), with each port's qdisc requeues across each.

## The recycle costs READ passes; its IOPS sweep

READ passes at `svc_reply_recycle` 0 (t2-r1536, r1538): 82.46 and
82.42 GB/s, each drive 13.05 to 13.36 and 12.85 to 13.11 in twoport's
units (10.2 to 10.4), rings 19 and 22%, the qdisc requeuing 1.2 M and
1.5 M a port.  At 1024 (t2-r1537): 80.90, 12.61 to 12.70 (10.0 to
10.1), rings 27 and 30%, 2.7 M and 2.8 M requeues.

Mike, 24 November: "clearly the recycle setting needs to be dialed in
more.  Please see what impact lower settings than 1024 have on the 4K
IOPS workload, the lowest value that benefit the 4K workload, maybe
with a little padding added.  Then see if that same setting allows for
READ passes to be over 82.  If not, then it would seem that recycle may
need to become an IOPS-only setting in settled-iops.sh".
[sweep-recycle-iops.sh](sweep-recycle-iops.sh): IOPS profile runs at
1024, 0, 256, 64, 512, 32, 128, 0, 1024 (t2-r1540 to r1548), the
recycle's counters after each.

### The sweep: t2-r1540 to r1548

| recycle | runs | M IOPS | server us a READ | reused of kept | evicted | head busy |
|---|---|---|---|---|---|---|
| 0 | r1541, r1547 | 3.69, 3.68 | 13.36, 13.39 | | | |
| 32 | r1545 | 3.74 | 13.18 | 62% | 72 M | 37 M |
| 64 | r1543 | 3.77 | 12.90 | 80% | 38 M | 19.5 M |
| 128 | r1546 | 3.77 | 13.07 | 94% | 11.4 M | 5.8 M |
| 256 | r1542 | 3.83 | 12.87 | ~100% | 0.16 M | 0.12 M |
| 512 | r1544 | 3.81 | 12.77 | ~100% | 0.01 M | 0.02 M |
| 1024 | r1540, r1548 | 3.78, 3.79 | 13.04, 13.00 | ~100% | | |

No new kernel warning in any; 0 and 1024 read the same at the start
and the end, so the sweep did not drift.  The gain is there from 64
(3.77 M against 3.68 and 3.69) and whole by 128; from 64 to 1024 the
values differ by less than the runs' spread.  At 64 a fifth of the
pages are evicted and the FIFO's head is often still with TCP; 256 and
up reuse nearly every page.  READ passes at 1024 held about 7874 pages,
some 164 an nfsd CPU, so a cap of 256 would barely bind them: 128 is
the lowest that keeps the gain with a margin, and the one that limits
a READ pass.  [ab-recycle128-read.sh](ab-recycle128-read.sh): READ
passes at 128, 0, 128, 0 (t2-r1549 to r1552).

### READ passes at 128; 128 settled

| run | recycle | GB/s | each drive | rings a / b | qdisc requeues a / b |
|---|---|---|---|---|---|
| t2-r1549 | 128 | 82.21 | 10.2 to 10.4 | 20 / 21% | +1.15 M / +1.56 M |
| t2-r1550 | 0 | 82.11 | 10.1 to 10.4 | 19 / 20% | +0.97 M / +1.34 M |
| t2-r1551 | 128 | 82.45 | 10.2 to 10.4 | 21 / 21% | +1.59 M / +1.45 M |
| t2-r1552 | 0 | 82.09 | 10.2 to 10.3 | 20 / 22% | +1.41 M / +1.27 M |

Every pass a PASS with no new kernel warning.  At 128 a READ pass reads
as at 0, the recycle still at work (270 M pages reused in t2-r1549, 6500
evicted), nothing like 1024's slow passes.  **Settled at 128 (Mike, 24
November: "if 128 holds, settle it at 128 in settled.sh")**: settled.sh
holds 128 at rest in every mode, the audit at the settled setting.

Then (Mike: "256 was able to get 3.83 M IOPS though, did you test 256
for READ?", "yes, settle 128 then queue the 256 tests"):
[ab-recycle256.sh](ab-recycle256.sh), READ passes at 256, 128, 256, 128
(t2-r1553 to r1556), then IOPS at 128, 256, 128, 256 (t2-r1557 to
r1560).

### 256 dropped; WRITE passes at 128

| run | recycle | pass | GB/s | rings a / b | qdisc requeues a / b |
|---|---|---|---|---|---|
| t2-r1553 | 256 | READ | 80.16 | 27 / 30% | +2.48 M / +3.03 M |
| t2-r1554 | 128 | READ | 82.36 | 20 / 22% | +1.60 M / +1.77 M |
| t2-r1556 | 128 | WRITE | 77.96 | | |
| t2-r1557 | 128 | WRITE | 77.93 | | |

At 256 a READ pass runs slow as at 1024, the drives at 10.0 each, so
**256 is dropped (Mike, 24 November: "ok, nevermind on 256.. clearly
too slow for READ")**: ab-recycle256.sh was stopped in t2-r1555's rest
before any load (its directory kept as `t2-r1555.stopped`), and its IOPS
half never ran.  128's READ passes read 82.21, 82.45 and 82.36.  The
WRITE passes at 128 (Mike: "please do some WRITE passes with 128") pass,
no drive stepped down and no new kernel warning.
