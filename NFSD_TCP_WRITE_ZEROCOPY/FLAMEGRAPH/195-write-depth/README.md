# Round 195: the WRITE pass over 78

Mike, 24 November: "start a round on the WRITE pass getting over 78".
The WRITE pass (`xeu-rig/write-check.sh`) has read 77.67 to 77.99 GB/s
in the last twelve passes, 78.07 once (t2-r1328), with each drive at
9.7 to 9.8 GB/s and `/sys/block` 98% busy.  Local fio writes 81.6 GB/s
on the same eight drives (1 MiB, 4 jobs at iodepth 32 a drive, round
56), and round 98 found 81 GB/s the drives' ceiling with nothing above
it.  So the pass is about 4% under what the drives take.  Round 98 also
found `/sys/block`'s busy figure misleading (a requeued request counts
twice): what counts is how deep each drive runs and whether it ever
runs dry.

## Step 1: the WRITE pass framed

[wframe.sh](wframe.sh) `<n>`: one `write-check.sh` at the settled
setting on EF5C, and from the load's 4th and 5th seconds: every half
second each drive's writes in flight and nfsd's threads by state
(running, in I/O wait, idle), 5 s of the mesh's memory and cache fills,
ten samples of the server sockets' Recv-Q (received, not yet read by
nfsd).  Against the client's 16 jobs a port at iodepth 16 of 8 MiB
(4,096 WRITE RPCs of 512 KiB a port in flight at most) and the loan
budget's 64 loaned 1 MiB WRITEs: which of them sets the drives' depth.
t2-r1630.

## t2-r1630: the drives run ~10 deep and sit empty 4% of the time

24 November, 23:11 to 23:13, EF5C at the settled setting.  **78.02
GB/s, PASS**, no drive stepped down, no new kernel warning, "the
settled setting" after.

| | t2-r1630 | beside |
|---|---|---|
| drives | 9.7 GB/s each, `/sys/block` 98% busy | 81.6 GB/s with local fio, 1 MiB x 4 jobs x iodepth 32 a drive (round 56) |
| drives' writes in flight | **9.7 on average** (8.7 to 10.7 by drive, at most 15 to 19); **under 8 in a third of the samples, at 0 in 4%** | local fio: 128 1 MiB writes queued a drive |
| nfsd's 512 threads | 11 running, **45 in I/O wait**, 457 idle | |
| memory, a byte written | 124.2 GB/s, 1.59 | |
| cache fills | 90.6 GB/s | |
| sockets' Recv-Q | 0.13 MB a socket | the held receive buffer, 512 KiB |

- **nfsd is not short of threads, and it reads what arrives at once**
  (457 idle; 0.13 MB unread a socket).  About 45 WRITEs are on the
  drives at a time, 5.6 a drive, each 512 KiB in two 256 KiB commands:
  the 9.7 in flight.
- **The loan window allows 10 a drive** (`svc_tcp_rx_target_window`,
  `TWO_WINDOW` 10), and a drive averages 5.6, so the window is not
  reached on average.  But it is per export, and a record held by its
  drive's window waits unread on its connection: the 16 connections a
  port are shared by the port's four mounts (one server address), so
  the WRITEs behind it, for the other three drives, wait too.  That is
  one way a drive runs dry while the client has hundreds of WRITEs
  queued for it.
- **A drive at 0 in 4% of the samples is about the gap**: 78.02 against
  81.6 is 4.4%.

## Next: what empties a drive

Candidates, each an A/B of WRITE passes framed as t2-r1630 (drives'
depth and time at 0, the region's peak beside the rate, as AGENTS.md
asks of anything that holds pages longer):

1. **The window's head-of-line wait**: `SRV_ALIAS=1` mounts each drive
   from its own server address, so each has its own 16 connections and
   a held record blocks only its own drive.  Four times the
   connections, each with its held receive buffer.
2. **The window itself**: 10 against 14.  Round 99 found 14 0.5% faster
   on 54 MiB held against 48, so it grows the region's footprint.
3. **Counting first**: how often and how long a record waits on its
   target's window, and on which connections, before either.

## Step 2: counting the window's waits (Mike: "yes, count the window waits first")

The receive budget's stats already count them: `target_paused` 7.47 M
against 140.5 M records admitted since the boot, about 5%
(`/sys/module/sunrpc/parameters/svc_tcp_rx_budget_stats`).
[window.bt](window.bt) times them: a refused `svc_tcp_rx_target_admit()`
(compiled `.isra.0`, so only its return value is read) pauses a record
unread on its connection; the connection is the one the thread is
receiving from (`svc_tcp_recvfrom()`'s `rq_xprt`, or the rtc work's
`svc_rtc_recv_step()`).  A pause runs from its first refusal to the
connection's next admission, and the bytes received and unread on the
connection when it begins are the WRITEs held behind it, for its own
drive and the other three.  Also the window's wakes.

`BT=window.bt wframe.sh <n>`: the framed WRITE pass of step 1, with
the trace from the load's 5th second for 8 s and the budget's stats
before and after it.  t2-r1631.

## t2-r1631: a connection is paused on a window 31% of its time

24 November, 23:20 to 23:22, EF5C at the settled setting, the trace
from the load's 5th second for 8 s.  **77.79 GB/s, PASS**, no drive
stepped down, no new kernel warning, "the settled setting" after.
Frame: memory 126.4 GB/s (1.62 a byte), cache fills 92.1, Recv-Q 0.13
MB a socket, the drives 9.3 writes in flight on average and at 0 in 6%
of the samples, nfsd 14 running, 44 in I/O wait, 455 idle.

| in the 8 s | |
|---|---|
| records admitted (budget stats) | 1.73 M |
| **records refused by their target's window** (`target_paused`) | **0.80 M**, 46% of admissions |
| pauses (a connection's first refusal to its next admission) | 442 k |
| **a pause** | **180 us on average**; 64 to 512 us for 78% |
| **paused in all** | **79.8 s of connection time: 31% of each of the 32 connections' 8 s** |
| bytes unread behind a pause when it began | 128 to 256 KiB for 46%, 32 to 128 for 36% |
| window wakes | 1.24 M |
| copied, not loaned (budget stats) | 0.11 M |

**The window is full nearly half the times a record arrives, though
its drive has only 5.6 WRITEs on it on average.**  A record takes its
place in the window at its first region skb, and keeps it until its
pages come back after the drive's write: through its own receive (a
512 KiB record at a connection's ~2.4 GB/s is about 210 us on the
wire) as well as its time on the drive (about 300 us).  So of a
drive's 10 places, about 4 are records still arriving, and the drive
gets the rest: 5.6 WRITEs, 9.7 commands deep.

**Each pause also stops its connection.**  The record waits unread at
its first region skb, and the 128 to 256 KiB behind it on the
connection (the next WRITEs, three in four for another drive) wait
with it, 180 us on average, 31% of every connection's time.  With a
port's four drives on the same 16 connections, a full window on one
drive takes connections away from the other three.  That is how a
drive runs dry (6% of the samples here) while nfsd has 455 threads
idle and the client has hundreds of WRITEs queued.

## Next: an A/B to take the pauses off the other drives

Three ways, each against the settled setting in WRITE passes framed as
these (drives' depth and time at 0, pauses, the region's peak):

1. **`SRV_ALIAS=1`**: each drive mounted from its own server address,
   so each has 16 connections of its own and a pause stops only its
   own drive's WRITEs.  No code; four times the connections (128), each
   with its held receive buffer, so the region's peak is the thing to
   watch.
2. **A window counted from a record's whole receipt**: its place taken
   when the record is all in, not at its first skb, so the window
   bounds the drive's WRITEs and not the ones still on the wire.  Code
   in sunrpc's window, the region's peak to watch the same.
3. **A larger window**: 14 against 10 (round 99: 0.5% faster, 6 MiB
   more held).

## Step 3: the A/B with a server address a drive (Mike: "run the SRV_ALIAS A/B, then the receipt-time window")

Mike: "we cannot have a server address per drive in general", so this
is a measure only: with each drive on connections of its own, a pause
stops only its own drive's WRITEs, and the A/B says what taking the
head-of-line wait off the other drives is worth at most.  The general
fix is the window counted from a record's receipt (step 4).
[ab-alias.sh](ab-alias.sh): framed WRITE passes in turns, t2-r1632 S
(settled), r1633 A (`SRV_ALIAS=1`), r1634 S, r1635 A, with the budget's
admissions and window refusals over each run and the region's pages in
use.

## t2-r1633: a server address a drive makes it worse (A/B stopped)

24 November, 23:41 to 23:47.  Mike stopped the A/B after its first
pair ("stop the A/B and start the receipt-time window"); t2-r1634 had
begun its client's mounts and was cleaned up (unmounted, unexported,
the client's scope and irqbalance back, no aliases left, "the settled
setting").

| | t2-r1632 S | t2-r1633 A (`SRV_ALIAS=1`) |
|---|---|---|
| GB/s | 77.70, PASS | **69.12, RERUN** |
| drives' writes in flight | 9.7, at 0 in 2% | **4.6, at 0 in 11%** |
| records admitted, refused by a window | 4.95 M, 2.17 M (44%) | 4.43 M, **4.41 M (99%)** |
| region in use: median, at most | 3,260, 3,514 | **5,257, 5,820** |
| connections | 32 | 128 |
| memory, a byte | 1.57 | 1.75 |

With 16 connections a drive, a drive has far more records arriving at
once, each holding a place in its window from its first skb: nearly
every record finds the window full, the drive gets 4.6 writes, and the
region holds 60% more pages for records in transit.  So it is not an
upper bound on taking the head-of-line wait away; it is the case where
counting a record from its first skb costs most, and it points at the
receipt-time window.

## Step 4: the window counted from a record's receipt

`d134470740d87` ("SUNRPC: Count a loaned record in its target's window
once received"): a record is admitted at its first region skb while
its target has a free place, and takes the place only at its
publication (`svc_tcp_rx_publish()`), once all of it is received; the
place goes back at its credit's return as before.  The window then
bounds the records the drive has been given.  Records admitted
together may take a target a few past the window as they are
published, at most one for each connection arriving at it.  No struct
changes: sunrpc 6A9D (`6A9D89128BB1D4E7612FBD4`), `build-sunrpc.sh` into
`/var/tmp/zc-run-logs/sunrpc-195-window`, its exports EF5C's, the stack
`…/sunrpc-195-window/stack` (stackF with that sunrpc).  No KUnit case
covers the window.

[ab-window.sh](ab-window.sh): 6A9D's stack (G) and the svc_rtc suite on
it, then framed WRITE passes in turns, t2-r1636 G, r1637 F, r1638 G,
r1639 F, with the budget's admissions and refusals and the region's
pages in use; a G pass under 77.6 stops it.  EF5C (F) put back after.
If G holds: a READ pass and IOPS on it, since the receive path is
theirs too.

## t2-r1636 to r1639: deeper drives, the same rate; dropped

24 to 25 November, 23:50 to 00:06.  The svc_rtc suite on 6A9D: **47 of
47**, no kernel warning (`/var/tmp/zc-run-logs/kunit-svcrtc-195-6a9d.out`).
All four passes PASS, no drive stepped down, no new kernel warning;
EF5C put back after, "the settled setting".

| | t2-r1636 G | t2-r1637 F | t2-r1638 G | t2-r1639 F |
|---|---|---|---|---|
| sunrpc | 6A9D | EF5C | 6A9D | EF5C |
| GB/s | 77.88 | 77.86 | 77.91 | 77.94 |
| drives' writes in flight, at 0 | 11.0, 4% | 9.7, 6% | 10.6, 4% | 9.3, 6% |
| records admitted, refused by a window | 5.01 M, 0.77 M (15%) | 5.00 M, 2.21 M (44%) | 5.01 M, 0.76 M (15%) | 5.02 M, 2.26 M (45%) |
| region in use: median, at most | 3,466, 3,795 | 3,255, 3,512 | 3,456, 3,883 | 3,275, 3,489 |
| memory GB/s, a byte | 132.4, 1.70 | 123.2, 1.58 | 133.2, 1.71 | 124.8, 1.60 |
| nfsd in I/O wait | 49 | 42 | 48 | 43 |

The change does what it was for: the windows refuse a third as many
records, and the drives run 1 to 1.5 writes deeper.  The rate does not
move (77.88 and 77.91 against 77.86 and 77.94), while the region holds
about 6% more pages and the memory carries 0.12 more bytes a byte
written.  **Dropped** (AGENTS.md: a change that holds more of the
region is not kept without a gain): `d134470740d87` is off the branch,
without a revert; the tip before is kept as
`kernel-7.3/canary.pre-drop-195`.  The code is as before the round;
6A9D's build stays in `/var/tmp/zc-run-logs/sunrpc-195-window`.

**So the drives' depth is not what holds the WRITE pass under 78.**
The drives write 9.7 to 9.8 GB/s at 9.3 deep and at 11.  Local fio's
81.6 was 1 MiB writes 128 deep a drive; the pass gives each drive
512 KiB WRITEs (wsize 512 KiB), each two loaned 256 KiB commands of
about 34 segments, about 10 deep.  The next measure is local fio in
the pass's own shape (512 KiB, 4 to 32 deep a drive) beside 1 MiB, to
see whether the drives themselves stop near 9.8 in it.

## Step 5: did the receipt-time window move the limit? (Mike: "are you certain that you didn't give up on receipt-time window too quickly?")

Taken again, the A/B fits a limit moved more than a depth that does not
matter.  The time at 0 (4% against 6% of the samples) is 8 samples
against 12 out of 192, too few to tell.  At the same 9.7 GB/s a drive
11 deep against 9.5 means each write takes about 13% longer on the
drive (Little's law).  And with 6A9D the memory carried 132 to 133
GB/s against 123 to 125 (1.70 bytes a byte against 1.58), past round
104's ~120 to 125 for mixed DMA; round 98 found a full memory slows the
drives.  The receipt-time window holds 6% more of the region, so more
of the records' pages leave the cache.  Two tests (Mike: "yes, run
both tests"):

1. **The drives' idle time and command latency, exactly**:
   [drive-lat.bt](drive-lat.bt), each data drive's time at each queue
   depth (block issue to completion, as round 98's `driveidle.bt`) and
   each command's latency.
2. **The receipt-time window at 8**: about EF5C's pages held, with the
   refusals still a third as many.

[ab-idle.sh](ab-idle.sh): framed WRITE passes with the trace in turns,
t2-r1640 F (EF5C), r1641 G (6A9D) at window 10, r1642 G at 8, r1643 F,
r1644 G at 10, r1645 G at 8.  6A9D's stack is the one of step 4 (its
commit kept on `kernel-7.3/canary.pre-drop-195`).

**t2-r1640 is not usable for the depth, and the A/B was restarted.**
`drive-lat.bt`'s time at each depth raced: each drive's last event
time is written from several CPUs at once, a later CPU's time came
before an earlier one's, and the sums wrapped (`@depth_us[16]` at 2.9
x 10^18).  Its command latencies are sound (2.33 M of 2.39 M commands
matched, 275 us on average, 64 to 512 us for 98%).  The pass read
76.20 GB/s (RERUN) under the trace.  The trace now times commands only,
and `depth.py` samples each drive's writes in flight every 2 ms
(`DEPTH=1` in `wframe.sh`, on CPU 55).  The A/B is t2-r1646 to r1651 in
the same order; t2-r1641 was stopped before it wrote anything and was
cleaned up (no client load, mounts or exports left).

## t2-r1646 to r1651: the window does not cause the drives' idle time

25 November, 00:24 to 00:44, framed WRITE passes with each drive's
writes in flight sampled every 2 ms (about 4,000 samples a drive) and
each command timed.  Before it, the pass t2-r1641 of the stopped first
A/B ran on after its script was stopped (TaskStop ended the script, not
its children), and the restart swapped sunrpc under it: it is set aside
as `t2-r1641-orphan-discarded`, and `settled.sh apply` put back the two
sunrpc settings it left (`svc_tcp_rx_budget_pages`,
`svc_tcp_rx_want_eighths`).  All six passes PASS, no drive stepped
down, no new kernel warning.

| | t2-r1646 F | r1647 G 10 | r1648 G 8 | r1649 F | r1650 G 10 | r1651 G 8 |
|---|---|---|---|---|---|---|
| GB/s | 77.71 | 77.94 | 77.71 | 77.78 | **78.02** | 77.83 |
| **drives idle** | **3.18%** | **3.18%** | **3.50%** | **3.47%** | **3.07%** | **3.40%** |
| 1 to 4 deep | 14.9% | 13.9% | 14.6% | 14.6% | 13.5% | 14.1% |
| 5 to 8 | 20.9% | 20.9% | 21.9% | 21.3% | 21.1% | 22.0% |
| 9 to 15 | 55.6% | 40.4% | 49.2% | 55.9% | 40.2% | 49.8% |
| 16 or more | 5.4% | **21.6%** | 10.7% | 4.8% | **22.1%** | 10.8% |
| mean depth | 9.4 | 10.1 | 9.4 | 9.4 | 10.1 | 9.4 |
| a command, issue to completion | 264 us | **291** | 264 | 260 | **293** | 264 |
| window refusals | 45% | 15% | 24% | 44% | 15% | 25% |
| region in use: median | 3,249 | 3,440 | 3,284 | 3,252 | 3,434 | 3,296 |
| memory GB/s, a byte | 126.3, 1.63 | 134.9, 1.73 | 126.7, 1.63 | 127.4, 1.64 | 135.4, 1.74 | 129.2, 1.66 |

With t2-r1632 and r1636 to r1639 (same builds, window 10, without the
2 ms sampling):

| | WRITE passes | mean |
|---|---|---|
| EF5C | 77.70, 77.86, 77.94, 77.71, 77.78 | 77.80 |
| 6A9D at window 10 | 77.88, 77.91, 77.94, 78.02 | **77.94** |
| 6A9D at window 8 | 77.71, 77.83 | 77.77 |

**What this answers (Mike: "Did it move the bottleneck such that drives
being idle didn't improve?"):**

- **The idle time is the same in every build, 3.1 to 3.5%, and the
  shallow time (1 to 4 deep) 13.5 to 14.9%.**  Neither comes from the
  window's refusals: a third as many refusals leave them where they
  are.  Whatever leaves a drive empty or shallow is elsewhere.
- **At window 10 the receipt-time window puts the extra depth where the
  drives are already busy**: 16 or more deep four times as often, each
  command 10% longer (291 to 293 us against 260 to 264).  That is the
  limit moved, as Mike asked: the drives given more do not complete
  more each, beside about 8 GB/s more memory traffic (1.73 bytes a byte
  against 1.63).  The net is a small, steady gain, 77.94 against 77.80
  (0.2%), for about 6% more of the region.
- **At window 8 it holds EF5C's pages and memory and gives EF5C's
  rate**, with half the refusals.

So the receipt-time window is a real gain of about 0.14 GB/s at window
10, bought with region pages, which AGENTS.md leaves to Mike; and it
does not reach the drives' 3% idle and 14% shallow time, which is
where 78 to 81.6 lies.  Its commit stays off the branch, on
`kernel-7.3/canary.pre-drop-195`, until Mike decides.

## Step 6: the client's steering (Mike: "are you using XTS and RDS on the client?", "yes, run both client steering A/Bs")

The client's two data ports (ens3np0 192.168.1.106 on node 0, ens6np0
192.168.0.106 on node 1; mlx5, 48 channels each), as they are at rest:

| | |
|---|---|
| XPS | on, mlx5's own map: tx-i on one CPU each (ens3np0 tx-0 on CPU 0; ens6np0's from CPU 24) |
| RPS, RFS | off (no `rps_cpus`; `rps_sock_flow_entries` 0, `rps_flow_cnt` 0) |
| aRFS | off (`ntuple-filters` off) |
| irqbalance | active at rest; `twoport.sh` stops it for a run and starts it after |
| a channel's interrupt on its tx queue's XPS CPU | **1 of 48 on ens3np0, 0 of 48 on ens6np0** (comp0 on CPU 8, comp1 on 21, comp2 on 11, ...) |

So a sent skb is completed and freed on another CPU than the one that
sent it, and the server's ACKs and replies are handled on a CPU RSS and
irqbalance chose, with nothing steering them to the CPU that consumes
them.  The rig has never set or measured the client's steering.

- [zc-steer.sh](zc-steer.sh), on the client as `/root/zc-steer.sh`:
  `save` (the interrupts' affinities, ntuple, the RFS table and flow
  counts at rest, into `/root/zc-steer-saved.txt`, taken 25 November),
  `align` (each `mlx5_comp<i>` on tx-i's XPS CPU), `arfs` (align, ntuple
  on, 32768 socket flow entries, 1024 a receive queue), `restore`.
  Checked at rest: align and restore move comp0 and comp1 to CPUs 0 and
  1 and back to 8 and 21, ntuple off, the table empty.
- `twoport.sh` has `CLI_PREP` and `CLI_UNPREP`: a command run on the
  client once its irqbalance is stopped, before the mounts, and one in
  the cleanup before the end audit and the irqbalance restart.
- [ab-steer.sh](ab-steer.sh): B the client as it is, L aligned, R
  aligned and aRFS, restored after every run.  Framed WRITE passes
  (`DEPTH=1`) in turns, t2-r1652 B, r1653 L, r1654 R, r1655 B, r1656 L,
  r1657 R; then READ passes (round 186's `frame.sh`), t2-r1658 B, r1659
  L, r1660 R.

### t2-r1652 to r1660: the client's steering costs, it does not help

25 November, 00:55 to 01:30, EF5C at the settled setting, the client
restored after every run (`client after: irqbalance active, ntuple off,
entries 0`; the server's end audit "the settled setting").

WRITE passes (`DEPTH=1`):

| | B (as it is) | L (aligned) | R (aligned + aRFS) |
|---|---|---|---|
| GB/s | 76.14 (r1652)*, **77.77** (r1655) | 77.46 (r1653), 77.48 (r1656) | 77.30 (r1654), 77.59 (r1657) |
| verdict | RERUN, PASS | RERUN, RERUN | RERUN, RERUN |
| drives idle | 4.80%, **3.10%** | 3.62%, 3.51% | 3.63%, 3.30% |
| 1 to 4 deep | 16.9%, 14.2% | 15.6%, 15.4% | 15.9%, 15.4% |
| memory, a byte | 123.6 1.62, 123.9 1.59 | 121.7 1.57, 122.5 1.58 | 120.7 1.56, 123.2 1.59 |
| client CPUs busy | 42%, 42% | 63%, 65% | 53%, 46% |

\* t2-r1652 was a slow pass (Recv-Q 0.74 MB a socket against 0.11 to
0.13 in all the others).

READ passes (round 186's frame), beside round 104's contrast (local fio
104.58 GB/s, iperf3 `-Z` 98.31, mixed memory about 140):

| | B (r1658) | L (r1659) | R (r1660) |
|---|---|---|---|
| GB/s | **82.42** PASS | 68.34 FAIL | 77.04 FAIL |
| DMA | 164.8 | 136.7 | 154.1 |
| memory, a byte sent | 102.5, 1.24 | 57.9, 0.85 | 84.7, 1.10 |
| cache fills | 93.9 | 77.7 | 87.8 |
| a socket: below TCP, Send-Q, not sent (MB) | 0.16, 0.52, 0.25 | 0.05, 0.36, 0.33 | 0.08, 0.42, 0.19 |
| drives' reads in flight | 12.5 | 7.1 | 10.3 |
| client CPUs busy | 79% | 85% | 83% |

- **The client's steering does not leave the drives idle on WRITEs.**
  Aligned or aRFS, they idle as much or a little more (3.3 to 3.6%
  against 3.1%), and every L and R pass is under the mark.
- **Aligning the interrupts with XPS puts them on the CPUs the pinned
  fio jobs run on.**  WRITEs cost the client 21 to 23 points of CPU
  more.  READs, where the client receives 82 GB/s, lose 14 GB/s: the
  client cannot keep up, the server has less below TCP and the drives
  run shallower.  aRFS takes back half of it (77.04), not all.
- irqbalance's placement, the interrupts away from the writers, is the
  better one on this client.  Nothing is changed; `zc-steer.sh` and
  `CLI_PREP`/`CLI_UNPREP` stay for later client A/Bs.  The client's
  saved state at rest is `/root/zc-steer-saved.txt`.

### aRFS alone, with and without XPS (Mike: "what about only enabling aRFS (so don't use XPS)?")

In R the alignment did the harm: it put the interrupts on the fio CPUs.
`zc-steer.sh` has two more modes, the interrupts left where irqbalance
put them: `arfsonly` (A: ntuple on, 32768 socket flow entries, 1024 a
receive queue) and `arfsnoxps` (X: that, every transmit queue's XPS map
cleared, so the queue is chosen by the flow's hash).  `savexps` saved
the 96 maps at rest into the client's `/root/zc-steer-xps.txt`, and
`restore` puts them back; checked at rest (comp0 stays on CPU 8, tx-0's
map cleared and back to CPU 0, ens6np0's to CPU 24).  `ab-steer.sh`
takes `RUNS=`: WRITE t2-r1661 B, r1662 A, r1663 X, r1664 B, r1665 A,
r1666 X, then READ t2-r1667 B, r1668 A, r1669 X.

#### t2-r1661 to r1664, stopped (Mike: "stop these runs")

| | B (r1661) | A, aRFS only (r1662) | X, aRFS, no XPS (r1663) | B (r1664) |
|---|---|---|---|---|
| WRITE GB/s | **77.75** PASS | 69.51 RERUN | 73.71 RERUN | 76.15 RERUN |
| drives idle | 3.26% | **11.09%** | 6.75% | 4.89% |
| 1 to 4 deep | 14.3% | 33.2% | 23.0% | 17.5% |
| drives' mean depth | 9.6 | 6.0 | 8.0 | 9.0 |
| nfsd threads in I/O wait | 42 | 26 | 33 | 41 |
| Recv-Q a socket | 0.13 MB | 0.08 | 0.12 | **0.67** |
| client CPUs busy | 43% | 50% | 48% | 41% |

- **aRFS on its own costs WRITEs 8 GB/s**, the drives idle 11% and
  shallow a third of the time: the client sends less.  Clearing XPS
  takes back half of it.  Neither is kept.
- **t2-r1664, B, is slow the way t2-r1652 was** (76.15 and 76.14, the
  server's sockets holding 0.67 and 0.74 MB unread against 0.08 to 0.13
  in every other pass).  Every run restarts the client's irqbalance,
  which may place its interrupts differently each time, so B is not one
  placement: a guess, not checked.
- Stopped in t2-r1665 (A): the loop, `twoport.sh` (its cleanup ran on
  the signal) and the pass's samplers ended by hand, the client
  restored (`zc-steer.sh restore`: interrupts, ntuple off, the RFS
  table, XPS maps), unmounted, its scope and irqbalance back, the
  exports removed, `settled.sh apply` "the settled setting", nothing
  left running.  The pass's directory is `t2-r1665-stopped`.

#### The slow B passes are the server's port a dropping, not the client (Mike: "check the client's irq placement in the slow B passes")

The runs record no client interrupt affinities, but they record the
client's per-CPU load (`cli-mpstat.txt`), its fio jobs' CPUs
(`cli-fio-cpu.txt`) and its queues' counters (`cli-ethtool-*`).  The
client is the same in the slow passes as in the fast: softirq and irq
365 to 381 CPU-% in all of t2-r1646, r1649, r1652, r1655, r1661 and
r1664; no client CPU over 52% busy; 11 to 13 receive queues carrying
the traffic, the busiest 12 to 18%.  The fio jobs move over 40 to 44 of
the 48 CPUs in every pass, so there is no placement that keeps
interrupts off them.

What differs is the **server's port a**:

| | port a GB/s | port b | port a ring drops | FIFO drops | TCPOFOQueue a second | zero windows advertised a second | drives of a |
|---|---|---|---|---|---|---|---|
| t2-r1652 | **37.22** | 38.91 | **16,750** | **1,192** | **1,800 to 3,300** | **4 to 48** | 9.3 to 9.4 |
| t2-r1664 | **37.28** | 38.88 | **15,018** | **504** | **2,000 to 2,600** | **17 to 48** | 9.3 to 9.4 |
| t2-r1655, r1661, r1646 | 38.90 | 38.80 to 38.87 | 237 to 332 | 0 | 25 to 84 | 0 | 9.7 to 9.8 |

From the pass's first second to its last, port a's NIC drops about
1,500 frames a second.  The flows refill by retransmission, the
segments after each hole wait in TCP's out-of-order queue (the 0.67
and 0.74 MB Recv-Q of the slow passes), and the server advertises
zero windows.  Port a's ring CPUs are not busier (CPU 0 38 to 44% busy
against 46% in t2-r1655), and its placement, rings (4 x 128) and flows
(16 placed) are those of the fast passes.  The rig records no per-ring
drops, so which of port a's rings drops is not known.

Of 108 two-port passes over 36 GB/s a port since t2-r1300, three have
a port over 5,000 ring drops, all tonight: t2-r1640 (port b, 21,841,
76.20 GB/s), t2-r1652 and t2-r1664 (port a).  The port is opened again
for every run, so the state is the run's, not the boot's.

#### Each ring's drops in the rig (Mike: "yes, add the per-ring drop counters to the rig")

`twoport.sh` (d458e95d3efdf) keeps each server port's whole `ethtool -S`
at the window's start and end (`srv-ethtool-<port>.0`, `.1`) and its
rings' interrupt CPUs (`srv-irqs-<port>.txt`), and `summary.txt` has a
line a port, `rings of <port> in the window:`: each ring's interrupt
CPU, its share of the frames, its tail drops (no buffer on the ring),
page_pool drops and driver drops, and its page_pool's slow allocations,
empty caches, refills and returns that found the ring full.  The first
run with it, t2-r1670, WRITE pass 77.80 GB/s PASS, the port's sums
unchanged (243 and 198 ring drops):

    rings of a in the window: ring 0 (CPU 0) 26%, drops tail 66 pp 0 sw 0,
      pp slow 51444 empty 51444 refill 443364, ring full 108965; ring 1
      (CPU 2) 25%, drops tail 37 ...; ring 2 (CPU 4) 24%, drops tail 64
      ...; ring 3 (CPU 6) 25%, drops tail 79 ...

At the normal rate each ring drops 40 to 80 frames in 10 s; the next
time a port drops 15,000 the line says which ring, and whether its
page_pool ran empty.

## Step 7: the drives' idle gaps, and what nfsd was doing (Mike: "catch the drives' idle gaps and see what nfsd was doing")

The drives are empty 3.1 to 3.5% of a pass, 1 to 4 deep another 14%,
whatever the loan window or the client's steering.  [gaps.sh](gaps.sh)
runs a WRITE pass and from the load's 6th second records every CPU for
1 s with perf: each drive command's issue and completion, nfsd's WRITE
start and done, sunrpc's connection enqueue and dequeue (with the time
the connection waited queued) and `svc_process`.  [gaps.py](gaps.py)
rebuilds each drive's exact depth from the commands (by device and
sector, in one thread: no race, unlike `drive-lat.bt`'s first form),
finds every gap from a drive's last command done to its next issue,
and follows the WRITE whose command ended the gap back through its
nfsd thread: where it was when the drive went empty, on the wire (its
connection not yet queued), queued (no thread had taken it), receiving
(a thread had it, `svc_process` not reached), decoding, or in nfsd (the
WRITE started, its command not issued).  Checked at rest on `dd`
writes to `/hs/nvme0` with 20 ms pauses: the pauses are found as gaps
and given to `dd`.

### t2-r1671: most of the idle time, the next WRITE had not reached nfsd

25 November, 02:03, `gaps.sh 1671`: WRITE pass 77.56 GB/s (RERUN, perf
recording every CPU for 1 s of it), no drive stepped down, no port
dropping (37 to 82 tail drops a ring).  1.012 s traced, 307,996 write
commands.  The first analysis said the drives were empty 0.35% of the
time: 49 commands were issued a second time before they completed
(requeued), `gaps.py` counted each as a new one and the drives' depth
drifted up, hiding their gaps.  Counted once (the fix is in `gaps.py`),
on the same trace:

- **The drives are empty 3.19% of the time**, as `depth.py`'s 2 ms
  samples said (3.1 to 3.5%): 1.66 to 5.54% a drive (nvme5 5.54,
  nvme6 4.35, nvme4 3.54; nvme2 1.66).
- **5,114 gaps in the second, short ones:** median 29 us, 90th
  percentile 100, 99th 294, longest 3.9 ms; gaps over 100 us hold 44%
  of the idle time.

Where the WRITE whose command ended each gap was when the drive went
empty:

| | of the idle time | of the gaps |
|---|---|---|
| **wire: its connection not yet queued for a thread** | **73.6%** | 34.5% |
| receive: a thread had it, `svc_process` not reached | 7.8% | 12.8% |
| nfsd: the WRITE started, its command not issued | 7.2% | 37.0% |
| queued: no thread had taken it | 4.8% | 6.1% |
| another thread's command (a kworker's) | 4.3% | 4.3% |
| decode | 2.4% | 5.3% |

The WRITEs that ended a gap took, median and 90th percentile: queued 6
and 13 us, receive 11 and 19, decode 3 and 6, from the WRITE's start to
its command 19 and 28.  So once a drive's next WRITE is at the server,
nfsd takes about 40 us to give it to the drive; the many short gaps
are mostly that (nfsd 37% of the gaps).  **Three quarters of the idle
time, and nearly all of the long gaps, are spent with nothing for the
drive at nfsd at all: the data had not arrived, or had arrived and its
connection had not been queued.**  The sockets' Recv-Q is low
(0.11 to 0.14 MB in the passes at this setting), so it is mostly the
first: each drive's 16 connections at times all go quiet, though the
client has hundreds of WRITEs issued for it.

Not yet known: whether bytes for the drive's connections arrived during
a "wire" gap and waited unqueued (a paused record, the loan window's
refusal, which pauses its connection unread), or nothing arrived, and
then whether the client had them sent.  The next trace adds
`sunrpc:svcsock_data_ready` and the window's pauses for the drive's
connections during each gap, and the client's per-connection send
queues.

### t2-r1672: a drive's next WRITE waits behind its connection

25 November, 02:14, `EXTRA=1 gaps.sh 1672 0.25`: WRITE pass 77.65 GB/s
PASS (perf recording 0.25 s of it), 78,621 write commands, 1,392 gaps;
the drives empty 4.02% of the traced time, the split of t2-r1671 again
(the WRITE that ended a gap on the wire for 76.2% of the idle time,
receiving 8.3, in nfsd 6.5).  350,614 data_ready events and 15,666
window pauses.

**All the data_ready events are on 32 connections.**  A port's four
drives are mounted from one server address (`a: /hs/nvme0 mounted from
192.168.1.213`, and nvme1 to nvme3 the same), so the client's NFS
mounts share one `nfs_client` and its 16 connections (`nconnect 16`):
each connection carries WRITEs for all four of its port's drives, one
record after another.  At 39 GB/s a port that is about 2.4 GB/s a
connection, so a 512 KiB WRITE takes about 210 us to arrive, longer
than the median gap (29 us).

The gaps whose WRITE was on the wire, by its connection when the drive
went empty:

| | of their idle time | of them | of all the idle time |
|---|---|---|---|
| **its connection had data arriving, not queued for this WRITE** | 50.0% | 78.8% | about 38% |
| **paused by the window** | 38.0% | 5.5% | about 29% |
| nothing on its connection until after | 12.0% | 15.7% | about 9% |

From the drive going empty to the WRITE's connection being queued:
median 31 us (90th percentile 97) when data was already arriving, 26
(152) when it came after.

What this says, with the caveat that it is 0.25 s of one pass:

- **The common case is the connection, not the client and not nfsd.**
  The WRITE for the empty drive was on a connection that was receiving
  other records: a connection is read one record at a time, and a
  record for another drive ahead of it holds the connection until it is
  in.  The data the drive needs is on the wire, queued behind other
  drives' data.
- **The window's pauses are few but long**: 5.5% of these gaps, 38% of
  their time.  A paused connection holds every record behind the
  refused one, whatever drive each is for, so one drive's window starves
  the other three's WRITEs on that connection.  The earlier A/B (the
  receipt-time window, a third as many refusals) left the idle time
  where it was, so fewer pauses alone do not remove it; that the
  pauses cost here is a measured share of one trace.
- **Little of it is the client sending nothing** (about 9% of the idle
  time).

So the drives go empty because four drives' WRITEs share 16 ordered
streams: the one a drive needs next is often behind others.  More
connections a port (nconnect), or the window pausing only the refused
record and not its connection, are the two levers this points at;
SRV_ALIAS (one address a drive) was the third, worse in its A/B and
ruled out for general use (Mike).

## Step 8: more connections a port (Mike: "yes, run the nconnect A/B")

The client in this tree allows nconnect up to 128 (`NFS_MAX_CONNECTIONS`
in `fs/nfs/internal.h`, against upstream's 16).  [ab-nconn.sh](ab-nconn.sh):
framed WRITE passes (`DEPTH=1`) at `NCONN` 16 and 32 a port in turns,
t2-r1673 16, r1674 32, r1675 16, r1676 32, then READ passes, t2-r1677
16, r1678 32; each with the flows placed, the region's pages in use,
the client's CPU and the rings' tail drops.  A 32 pass that does not
place 32 flows a port stops it.

### t2-r1673 to r1677: more connections overrun the rings; one ring's drops found

25 November, 02:22 to 02:39, EF5C at the settled setting.

| | t2-r1673, 16 | r1674, 32 | **r1675, 16** | r1676, 32 |
|---|---|---|---|---|
| WRITE GB/s | 76.21 RERUN | 74.74 RERUN | **77.76 PASS** | 73.06 RERUN |
| drives idle | 4.62% | 5.76% | **3.26%** | 7.80% |
| 1 to 4 deep | 17.7% | 19.1% | 14.8% | 22.1% |
| flows placed a port | 16 | 32 | 16 | 32 |
| tail drops (all rings) | 17,922 | 9,958 | 447 | 27,666 |
| FIFO drops a / b | 466 / 0 | 5,751 / 3,708 | 0 / 0 | |
| region: median, at most | 3,912, 5,550 | 3,968, 4,479 | 3,245, 3,562 | 5,509, **8,939** |
| memory, a byte | 123.2, 1.62 | 127.4, 1.70 | 124.9, 1.61 | 124.0, 1.70 |
| Recv-Q a socket | 0.69 MB | 0.21 | 0.12 | 0.61 |
| client CPUs busy | 42% | 42% | 43% | 40% |

- **nconnect 32 is worse**: 73 to 75 GB/s, the drives idle 5.8 to 7.8%.
  Twice the connections bring more at once: every ring of both ports
  drops (960 to 1,480 tail drops a ring in t2-r1674), the NIC's FIFO
  too, and the region's peak reaches 8,939 pages, 2.5 times the
  baseline's, which the region rule does not allow.  Not kept; the
  A/B was stopped after the WRITE passes (Mike's rule on runs that
  decide nothing), with t2-r1677's READ at 16 left to finish: **82.50
  GB/s PASS**, DMA 165.0, memory 102.5 GB/s, 1.24 a byte, no tail drop
  (local fio 104.58, iperf3 `-Z` 98.31).
- **t2-r1673 is the slow state again, and the per-ring line finds it
  on one ring: port a's ring 1 (CPU 2) has 17,569 of the port's 17,711
  tail drops**, with the same share of frames as the others (24%).
  Its page_pool went to its slow path 67,213 times against 47,943 to
  51,110 on rings 0, 2 and 3, refilled less (388,941 against 407,709
  to 424,317), and its returns found its recycle ring full 131,665
  times against 103,929 to 109,608.  The ring runs short of buffers
  while pages returned for it overflow its recycle ring: where the
  returned pages go (the region's slots or released), not the ring's
  CPU, is the next look.  The state also holds more of the region
  (median 3,912 against 3,245).
- The watch on t2-r1677's end looked for "read-check.sh 1677", which is
  in its own command line, and never ended: the mistake AGENTS.md
  warns of.  The pass itself had ended; the host was checked directly
  (no pass left, nothing mounted or exported, "the settled setting").

## Step 9: a window refusal that holds only the refused record (design; Mike: "design the window pause that holds only the refused record")

Today a record refused by its target's window
(`svc_tcp_rx_target_admit()` false at its first region skb) pauses its
connection: `svc_tcp_recv_skb()` stops at that skb, the transport waits
on the target's FIFO, and every record behind it on that connection,
for any of the port's four drives, waits unread with it.  With the
held receive buffer at 512 KiB (`TWO_RCVBUF`), one 512 KiB WRITE, the
refused record's rest is mostly still on the client, so once a place
frees it still takes about 210 us to arrive before nfsd can issue it.

### The change

1. **Read the refused record on, and hold it.**  At a refusal, if the
   connection holds no refused record already, the record is marked
   held (`state->target_hold = t`, `svsk->sk_rx_target_held = true`)
   and read on as an admitted one: the budget's admission and charge
   are as now, so every page it borrows is still bounded by the
   budget (64 WRITEs).  It takes no place in the window.
2. **One held record a connection.**  A refusal on a connection that
   already holds one pauses the connection as now.  So the change adds
   at most one record a connection (32 on the rig) to what is borrowed.
3. **Release the connection, then wait for the place.**  At the record's
   publication `svc_tcp_recvfrom()` calls `svc_xprt_received()` as
   now, so another thread reads the connection's next record, and then,
   before returning the record, the thread waits for a place: a waiter
   on its stack (task, ticket, target) goes on the target's FIFO in
   ticket order, among the paused connections.
4. **A returned place is handed to the oldest waiter.**
   `svc_tcp_rx_target_wake()` takes the place for a held record itself
   (`inflight` raised by the waker, the record counted), clears the
   connection's `sk_rx_target_held` and wakes the thread; a paused
   connection is enqueued as now.  The record goes to nfsd fully
   received, so the drive gets it a wake (about 10 us) after the
   place frees, not a wire time later.
5. **Only nfsd threads hold.**  An rtc pass (READs only today) never
   holds a record: it pauses as now (`current_work()` is its work
   item).
6. **Teardown and the window's change.**  The places come back as the
   target's records in flight complete, whatever this connection does,
   so the wait ends.  A thread asked to stop
   (`svc_thread_should_stop()`), or a window set to 0, takes its place
   over the window and goes on; a transport closed meanwhile sends its
   reply into a closed socket, as any call does.

Counters: `target_held` (records held) and `target_held_wait_us`
beside `target_paused` in `svc_tcp_rx_budget_stats`.  KUnit: the
window has no case today; this adds one for the hold, the second
refusal's pause, the hand-off in ticket order and the stop.

### What it costs and what it can gain

- **The region**: a held record's pages are borrowed for its wait
  (today part of them sits in the socket's skbs, the rest on the
  client), and its connection reading on lets the next record come.
  At most one record more a connection: 32 records of 32 pages, 1,024
  pages over the baseline's 3,562 peak in the worst case; the budget
  bounds it in any case.  The region rule applies: the A/B reports the
  peak beside the rate, and a raised peak is Mike's to decide.
- **Threads**: at most 32 of nfsd's 512 asleep holding a record.
- **The drives' depth stays at the window** (a held record is not
  issued), unlike the receipt-time window, which put the extra depth
  on drives already busy and lengthened their commands by 10%.
- **The gain is uncertain, and the evidence leans small.**  In
  t2-r1672's trace the window's pauses held about 29% of the drives'
  idle time (3.2%), which would put the ceiling near 0.9% of the
  drives' time, about 0.7 GB/s.  But the receipt-time window cut the
  refusals by two-thirds and left the idle time where it was (step
  5), so taking pauses away has not, so far, emptied the drives
  less.  What the hold does differently is release the connection on
  every first refusal while keeping the drives at the window.  It
  does nothing for the larger share, the 38% where the drive's next
  WRITE is behind other drives' records on an unpaused connection.

The A/B, if built: sunrpc from EF5C's source with the change (no struct
change that re-versions exports: `struct svc_sock` and the rx state
gain fields private to svcsock.c, to be checked with
`build-sunrpc.sh`'s symvers compare), the svc_rtc suite and the new
window case on it, then framed WRITE passes in turns against EF5C with
`DEPTH=1` and the per-ring lines, the held count and wait beside the
pauses, and a READ pass on it.

## Step 10: the slow ring looked for, then the record hold built and A/B'd (Mike: "design the window pause that holds only the refused record, then chase port a's ring 1", "build the record-hold change and run its A/B")

### The slow ring: polled late, not short of pages

From t2-r1673's counters, and the three dropping rings of t2-r1676:

- **The dropping ring receives about 21.6 frames for each frame it
  sends, against 16.1 to 16.3 on every other ring** (t2-r1676's three:
  18.3 to 18.6 against 16.6).  It sends fewer ACKs for what it
  receives: it is polled later and merges more into each GRO packet.
- Its page_pool goes to its slow path more (67k against 48k to 51k)
  and its returns find its recycle ring full more (132k against 104k to
  110k), but the slow path hands it pages: no `pp` drop on any ring.
- Its CPU is not busy on average (CPU 2: 73% idle in t2-r1673), and
  the flows on it are no different (two in t2-r1673; two on a ring
  that did not drop in t2-r1670).

`twoport.sh` (`317940878a12d`) now has, for each ring, the frames
received for each sent and its CPU's softnet counts (net_rx_action's
time squeezes; `processed` counts only the backlog, not a ring's
frames), each ring's drops, slow allocations and frames every second
(`ring-sec-<port>.tsv`), and with `NAPI=1` 3 s of each ring's NAPI
polls.  [catch-ring.sh](catch-ring.sh) ran t2-r1678 (77.82), r1679
(77.88) and r1680 (77.84), all PASS and no ring in the state (each
ring 16.2 to 16.3 frames a frame sent; 123k to 130k polls in 3 s, 7 to
9% of them at their whole budget), and was stopped for the A/B.

**The A/B's t2-r1682 (EF5C) caught it, on port b's ring 0 (CPU 56)**:
17,255 of 17,680 tail drops, 21.7 frames a frame sent, slow
allocations 64k against 48k to 51k, **no time squeeze on any ring
CPU**, and drops of 1,050 to 1,830 every second from the window's
first second (the load's 25th), while ring 1 beside it dropped 0 to 10
a second.  So the state is in place before the window and steady, a
ring polled late without net_rx_action running out of budget.  The
NAPI probe was off in the A/B; the next look is a pass in the state
with it on (`NAPI=1`), for the dropping ring's poll gaps.

### The record hold

`a9b19fecebeec` ("SUNRPC: Hold a record its target's window refuses,
not its connection"), as step 9 designed it: a connection's first
refused record is read on and held, the connection released at its
publication, its thread waiting on the target's FIFO by ticket and
handed the place by the record returning it; one held record a
connection, a second refusal pausing as before; a work item's pass
never holds or sleeps; a wait looks for a place itself every second.
`svc_tcp_rx_budget_stats` counts `target_held` and `target_held_us`.
A field in `struct svc_sock` re-versions 289 of sunrpc's exports, so
the stack is built whole: `build-svcstack.sh` into
`/var/tmp/zc-run-logs/svcstack-195-hold`, sunrpc 6526
(`65261B76A4CB25B674026CA`), nfsd 3B32's source.  No KUnit case covers
the window or the hold yet.  The svc_rtc suite on 6526: **47 of 47**,
no kernel warning (`/var/tmp/zc-run-logs/kunit-svcrtc-195-6526.out`).

[ab-hold.sh](ab-hold.sh), 25 November, 16:31 to 16:51, framed WRITE
passes with `DEPTH=1`; no drive stepped down and no new kernel warning
in any; EF5C put back after, "the settled setting":

| | t2-r1681 H | t2-r1682 F | t2-r1683 H | t2-r1684 F |
|---|---|---|---|---|
| sunrpc | 6526 | EF5C | 6526 | EF5C |
| GB/s | **78.08** PASS | 76.15 RERUN (the slow ring) | **78.15** PASS | 77.70 PASS |
| drives idle, mean depth | 2.95%, 10.2 | 5.07%, 9.1 | 2.89%, 10.3 | 3.27%, 9.5 |
| 16 or more deep | 23.5% | 6.7% | 23.5% | 5.6% |
| records admitted | 5.00 M | 4.89 M | 5.03 M | 4.94 M |
| connections paused by a window | 0.55 M | 2.11 M | 0.56 M | 2.14 M |
| records held, their mean wait | 1.53 M, 95 us | | 1.56 M, 95 us | |
| region in use: median, at most | 3,529, 4,212 | 3,793, 5,517 | 3,541, 4,103 | **3,239, 3,576** |
| memory GB/s, a byte | 136.6, 1.75 | 123.5, 1.62 | 136.8, 1.75 | 124.6, 1.60 |
| tail drops, the most on a ring | 1,521, 257 | 17,680, 17,255 | 1,747, 338 | 429, 78 |

READ on H, t2-r1685: **82.13 GB/s PASS**, no new kernel warning, no
ring drop (EF5C's t2-r1677: 82.50; local fio 104.58, iperf3 `-Z`
98.31; the READ check does not frame memory, so DMA and memory a byte
are not measured for it).

- **The hold writes 78.08 and 78.15, the round's first passes over 78**,
  against 77.70 here and 77.70 to 77.94 in the round's other EF5C
  passes: about 0.4 GB/s, three times the receipt-time window's gain.
  The pauses fall by three quarters.
- **It holds more of the region**: median 3,529 to 3,541 against 3,239
  (+9%), at most 4,103 to 4,212 against 3,576 (+15 to 18%), and the
  memory carries 0.15 more bytes a byte written (1.75 against 1.60).
  AGENTS.md leaves a change that holds more of the region to Mike.
- **Where the gain comes from is the drives' depth**, as with the
  receipt-time window: a held record reaches its drive a wake after
  its place frees rather than a wire time later, so more of the window
  is at the drive (16 or more deep four times as often); the idle time
  moves less (2.9% against 3.3%).
- The rings drop about four times as much as EF5C's clean pass (1,521
  and 1,747 against 429), none in the slow state: the connections read
  on and bring more at once.

`a9b19fecebeec` stays at the tip, and the stack in
`/var/tmp/zc-run-logs/svcstack-195-hold/stack`, until Mike decides on
the region; nothing of it is in `updates/`.

## 11. Three more WRITE checks on the hold (25 November, evening)

Mike: "inclined to keep it, but do run 3 more WRITE checks".
`checks-hold.sh`, plain `write-check.sh` passes on H (sunrpc 6526), no
probe:

| | t2-r1686 | t2-r1687 | t2-r1688 |
|---|---|---|---|
| GB/s | **78.07** PASS | **78.07** PASS | **78.19** PASS |
| records admitted | 5.01 M | 5.01 M | 5.05 M |
| connections paused | 0.57 M | 0.55 M | 0.57 M |
| records held, their mean wait | 1.55 M, 95 us | 1.54 M, 92 us | 1.57 M, 95 us |
| tail drops, the most on a ring | 1,293, 245 | 1,523, 410 | 1,822, 276 |

Five passes on the hold, 78.07 to 78.19, none in the slow ring state
(three EF5C passes in a row missed it too, t2-r1678 to r1680, so this
does not show the hold avoids it).

**The cost is memory, not copies.** The copies are the same share on
both stacks (6.25% of records: 312,508 of 5.00 M on H in t2-r1681,
308,955 of 4.94 M on F in t2-r1684), and the cache fills are flat (90.6
against 91.5), so the 12 GB/s more memory (136.7 against 124.6, 1.75
against 1.60 a byte) is most likely more of the data in flight going to
DRAM and back, the write-back round 194 found for READs; no WRITE pass
has counted it.  136.7 GB/s is 98% of the 140 the memory carries with
both directions mixed (round 104), while nfsd's CPUs are about two
thirds idle (29.6% busy on F, 32.5 to 33.3% on H, under the depth
probe).  Mike asked whether memory a byte written should be an
invariant beside the CPU; the proposal is a rule as the region's, a
WRITE change not raising it by more than the passes' spread (about
0.02), for Mike to decide.  The host is back on EF5C (`updates/` holds
it again); the hold stays at the tip.

## 12. A profile of the two-port WRITE (t2-r1689)

`wprofile.sh 1689` on H: one `write-check.sh` at `WARM=5 RUNTIME=20`
(78.00 GB/s under the probe) with 8 s of `perf record -a -g` at 999 Hz
in its full-rate seconds, each sample charged by `stages-w.awk`.
1,191,361 WRITEs in the 8 s (149 k a second, 512 KiB each).

The samples are not time here: they make 234 us a WRITE on nfsd's CPUs
and 78 on the rings', where mpstat over the run has 15.7 nfsd CPUs and
3.0 ring CPUs busy, 105 and 20 us a WRITE.  So the shares are read,
and turned into time with mpstat's busy, as `flame.sh` does:

| stage | share of nfsd's | us a WRITE | share of the rings' |
|---|---|---|---|
| RPC receive (socket) | 19.0% | 20.0 | |
| TCP/IP send | 13.4% | 14.1 | |
| TCP/IP receive (RPS) | 12.5% | 13.1 | 23.1% |
| block, NVMe, iomap | 10.0% | 10.5 | |
| nfsd WRITE and XDR | 9.2% | 9.7 | |
| sunrpc (rtc, dispatch) | 8.1% | 8.5 | |
| XFS | 6.3% | 6.6 | |
| skb and page free | 5.0% | 5.3 | 12.0% |
| scheduler, wakeups | 5.0% | 5.2 | |
| softirq (other) | 3.6% | 3.8 | 23.7% |
| NIC driver (xeu) | 1.0% | 1.1 | 37.7% |

- **ACKs are 9% of nfsd's CPU**: `tcp_send_ack` from `__tcp_cleanup_rbuf`
  as the receive reads (7.4%) and from `__tcp_ack_snd_check` (1.6%);
  the replies' `tcp_sendmsg` is 7.1%.  The qdisc lock under
  `__dev_xmit_skb` is 1.9%.
- **Locks are about 10% of nfsd's leaves**: `_raw_spin_lock` 4.0%
  (half the qdisc's), `_raw_spin_unlock_irqrestore` 3.7% (2.1% from
  `wake_up_process`), the slow path 1.0%.
- The loan's own table (`rx_loan_table_release`,
  `__rx_loan_table_append_ref`, `rx_loan_prefetch_pages`) is 3.4%.
- The rings: `handle_softirqs` 20%, `xeu_tx_poll` 7.9%,
  `napi_build_skb` 7.0%, `xeu_rx_poll` 6.9%, GRO about 12%.

Files: `/var/tmp/zc-run-logs/t2-r1689/` (`stages.txt`, `leaf-*.txt`,
`nfsd.svg`, `rings.svg`), the record in `/dev/shm/zc-w195-1689.data`.
