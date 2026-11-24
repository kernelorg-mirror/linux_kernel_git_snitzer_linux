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
