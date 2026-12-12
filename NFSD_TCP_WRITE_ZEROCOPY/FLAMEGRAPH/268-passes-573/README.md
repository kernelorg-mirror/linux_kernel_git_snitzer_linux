# Round 268: the WRITE and READ passes on build 573 (11 December)

Mike, 11 December: "ok, now please perform a WRITE pass and a READ
pass", then "yes, run bringup then the WRITE and READ passes".

## Why

tardis2 came back on build 573 (`7.3.8-24.hs.573.canary.2`) after the
rtc KUnit suite oopsed it (see [`kunit-rtc-real`](../../kunit-rtc-real/README.md)).
Before this round, build 573 had only IOPS on record: 1.56 M with the
rtc KUnit counter's shared atomic, and 4.59 M with it made per CPU
([round 267](../267-rtc-active-percpu/README.md)).  These passes show
whether WRITE and READ hold on that kernel.  The loaded sunrpc is
`3D237F067BE4DDDC30C917B`.

The boot was not brought up before this round: `settled.sh audit rest`
had 50 items BAD (no receive region, xeu defaults, no drive mounted).
`bringup.sh 32768 256` ran first (log `bringup-1211.log`): kdump armed,
all eight drives mounted, both ports answering ping.

## What runs

[passes268.sh](passes268.sh) `2268`: `write-check.sh`, then
`read-check.sh`, each run once more on RERUN.  Each runs `settled.sh
apply` before and after itself (Mike agreed to that on this boot).  The
run numbers start at t2-r2268, leaving t2-r2264 to r2267 to the
lost runs of round 267.  Logs are in `/dev/shm/zc-run-logs` and are
copied to the client's `/var/tmp/tardis2-runlogs` after each pass.  The
results and each pass's summary go into this directory once the run
ends.  Nothing of the run is written to `/` (the root drive is
failing).  The journal was put back on `/run` (volatile) at 22:20,
after bringup's `crashlog.sh` had made it persistent; the passes
started a few minutes before that.

## What would decide it

The WRITE pass passes at 77.6 GB/s or more with no drive stepped down
and no new kernel warning; RERUN below that, and below twice is a
regression.  The READ pass passes at 81.0 GB/s or more with no new
kernel warning; 80.0 to 80.99 is RERUN, and below 80.0 (or 80.0 to
80.99 twice) a regression.  Build 565 read 77.15 to 79.89 at the
settled Y and wrote 78.78 to 78.92 (round 266), so READ below the mark
is expected; what matters is whether 573 reads as 565 did.  A
regression against 565 is this round's to chase with profiles (Mike:
"there may be perf work required to find source of regressions").

## Results

`passes268.sh 2268`, 22:18 to 22:28.  The settled setting was applied
cleanly before each pass and held after it.  Summaries in this
directory ([write-2268.log](write-2268.log),
[read-2269.log](read-2269.log), [passes268.log](passes268.log)); the
full run logs are on the client in `/var/tmp/tardis2-runlogs`
(`t2-r2268`, `t2-r2269`, `passes-268`, `bringup-1211.log`).

| run | pass | result | port a | port b | drives | new kernel warnings |
|---|---|---|---|---|---|---|
| t2-r2268 | WRITE | **79.19 PASS** | 38.90 (wire 39.26), 54.7 / 71.8 ms | 40.29 (wire 40.69), 52.7 / 69.7 ms | writing 9.7 to 9.8 (a), 10.1 (b), busiest 91% / 93%, none stepped down | 0 |
| t2-r2269 | READ | **77.00 FAIL** | 37.95, 7.07 / 8.59 ms | 39.05, 6.87 / 8.36 ms | reading 9.6 to 9.7 (a), 9.8 to 9.9 (b), busiest 98% / 99% | 0 |

Completion times are mean / p99.  The WRITE pass had ring drops (13
on port a, 107 on b) with no FIFO drops.

- **WRITE holds:** 79.19 against build 565's 78.78 to 78.92
  (round 266), above the 77.6 mark.
- **READ fails the 81.0 mark, as build 565 did, and is not a
  regression against it.**  At 77.00 it is below 80.0, so it was not
  run again.  Build 565 read 77.15 to 79.89 at the settled setting in
  round 266, also FAIL, with the drives 98 to 100% busy at 9.6 to 10.0
  GB/s each.  This READ has the drives in the same state (98 to 99%
  busy, 9.6 to 9.9 each).  That is round 264's mesh congestion, not a
  new cost in 573's server: the drives are the limit in both.  77.00 is
  0.15 below 565's lowest (77.15, t2-r2251), from one run; that is
  small beside 565's own 2.7 GB/s spread.
- **No perf work is called for by these two passes.**  A profile would
  be the next step only if a READ falls clearly below 565's range, or
  the drives are not the limit.

## Second part: an IOPS pass, then another READ pass

Mike, 11 December: "now run an IOPS pass and then another READ pass".
[passes268b.sh](passes268b.sh) `2270`: round 266's IOPS pass
(`settled-iops.sh` with round 108's `nfs4k.sh`, 4 KiB random READ at
iodepth 96 over two ports) as t2-r2270, then `read-check.sh` as
t2-r2271 (once more on RERUN).  Logs are kept as in the first part.

What would decide it: IOPS against build 565's 4.56 to 4.64 M and
round 267's 4.59 M after the fix; a run near 1.56 M would mean the
counter's cost is back.  The READ pass's second run says whether
t2-r2269's 77.00 is the drives' spread or a lower level.

### Results (second part)

`passes268b.sh 2270`, 22:29 to 22:39; summaries
[iops-2270.log](iops-2270.log), [read-2271.log](read-2271.log),
[passes268b.log](passes268b.log); full logs on the client.

| run | pass | result | detail |
|---|---|---|---|
| t2-r2270 | IOPS | **4.63 M** (2.30 / 2.32 M) | completion 1.16 / 2.70 ms; server 80% (busiest 96%), client 89% |
| t2-r2271 | READ | **76.58 FAIL** | port a 37.57, b 39.00 GB/s; drives reading 9.5 to 10.0 GB/s each, 99% busy; no new kernel warnings |

- **IOPS holds** at build 565's 4.56 to 4.64 M: round 267's fix holds.
- **READ is 4.4 GB/s below the 81.0 mark,** with t2-r2269's 77.00:
  two passes at 76.6 to 77.0 on this code, with the drives 99% busy at
  about 9.7 GB/s each, against about 13 alone.  Part three measures it.

## Third part: READ framed, then READ profiled

Mike, 11 December: "to be clear, READ is meant to hold at 81.. we're
now at 77.. very concerning trend in the wrong direction".  The code
has changed a lot since the earlier passes, so their trend does not
locate the cost: this part measures the current code.  Then: "yes, run
prof-read.sh after the passes finish.  But recall we had a nice win
recently … please reference that as a key finding and compare with
this READ run's byte-per-byte read".

**The key finding to compare against: round 266, pages reused early
(`svc_reply_tx_volatile=Y`).**  On build 565 it took the server's
memory traffic to **0.98 and 1.00 bytes per byte sent** (t2-r2252,
t2-r2254; iperf3 `-Z` reads 0.99), against 1.16 and 1.18 at N, 13 GB/s
less memory, and READ 1.2 GB/s faster.  `settled.sh` holds it at Y on
tardis2 since 10 December (`3befe0b758b5`); it reads Y on this boot.

What runs, once part two has ended ([passes268c.sh](passes268c.sh) `2272`; the switch's stats are kept before and after the framed pass):

1. **t2-r2272, round 186's `frame.sh`:** an unprofiled READ pass with
   round 266's columns.  These are the mesh's memory requests and cache
   fills (memory bytes per byte sent), DMA, the server sockets' Send-Q,
   and the drives' reads in flight.  `read-check.sh` does not count
   these, so t2-r2269 and t2-r2271 have no memory figure.
2. **t2-r2273, `xeu-rig/prof-read.sh`:** a READ pass profiled on both
   hosts by counted cycles.  It gives cycles per READ by stage, leaf
   functions and flame graphs, set beside round 260's t2-r2189 (84.32
   GB/s; nfsd 69.48 k and rings 51.73 k cycles a READ).

What would decide it:
- **Memory per byte near 1.00, as in round 266:** the reuse still holds
  on 573, and the 4 GB/s lost to 81 is elsewhere.  The drives (98 to
  99% busy at 9.6 to 9.9 GB/s each, against about 13 alone) and the
  profile's stages say where.
- **Memory per byte back near 1.16 to 1.18:** the reuse is not taking
  effect on this kernel, through the switch's stats (pages reused,
  evicted) or a path that now copies.  The profile says which.

### Results (third part)

`passes268c.sh 2272`, 22:40 to 22:50.  Summaries are in this directory
([frame-2272.log](frame-2272.log), [prof-2273.log](prof-2273.log),
[passes268c.log](passes268c.log), `t2-r2272/frame.txt`,
`t2-r2273/stages.txt`, `cstages.txt`, the leaf lists and
`cycles-check.txt`).  The flame graphs and the full logs are on the
client in `/var/tmp/tardis2-runlogs/t2-r2272` and `t2-r2273`.

| run | pass | result | drives |
|---|---|---|---|
| t2-r2272 | READ, framed | **76.61 FAIL** | 9.5 to 9.9 GB/s each, 98 to 99% busy |
| t2-r2273 | READ, profiled | **78.58 FAIL** | a 9.4 to 9.5, b 10.2 GB/s each |

**Memory per byte, against round 266's key finding:**

| | round 266 at Y (565) | t2-r2272 (573) |
|---|---|---|
| READ, GB/s | 78.21, 79.00 | 76.61 |
| memory, a byte sent | 0.98, 1.00 | **1.01** |
| memory, GB/s | 76.3, 78.7 | 77.4 |
| DMA, GB/s | 156.4, 158.0 | 153.2 |
| cache fills | 88.7, 90.2 | 86.9 |
| drives' reads in flight | 15.2, 15.0 | 15.7 |

**Pages reused early still hold on 573.**  The framed pass read 1.01
memory bytes per byte sent, against 0.98 and 1.00, and against 1.16 to
1.18 without the reuse.  The switch's stats over that pass: 252.8 M
pages sent, 252.8 M reused, 53 k evicted, `sent_evicted` 0.  The
memory saving is intact, so the READ shortfall is not lost reuse.

**Server and client CPU a READ, against round 260's t2-r2189** (84.32
GB/s, build 558, sunrpc FEAD):

| | t2-r2189 | t2-r2273 | change |
|---|---|---|---|
| server, µs a READ (nfsd + rings) | 43.46 | 44.31 | +0.85 (+2%) |
| server, k cycles a READ, nfsd CPUs staged | 47.33 | 50.54 | +3.2 |
| server, k cycles a READ, rings staged | 39.58 | 38.08 | -1.5 |
| client, µs a READ staged | 86.93 | 82.59 | -4.3 |
| READs in the 8 s window | 2,576,932 | 2,408,978 | -6.5% |

The stages that grew most on the server, in µs a READ: TCP/IP send
+0.81 (`skb_splice_from_iter` 1.02 to 1.30, `xeu_tx_tso` 0.57 to
0.85), block, NVMe and iomap +0.48 (`bio_split_io_at` 0.145 to 0.252,
+74%), softirq +0.34.  sunrpc fell 0.37 (`svc_reply_recycle_take` gone
from the top) and skb and page free fell 0.35.

- **Neither host's CPU is the limit.**  The server costs 2% more a READ
  than at 84.32 GB/s and keeps idle cycles (nfsd CPUs 24.43 k cycles
  idle a READ).  The client costs less a READ than then.
- **The drives are the limit, and they are slower per byte than
  when READ held.**  In t2-r2189 they read 10.5 to 10.6 GB/s each.
  Here they read 9.4 to 10.2 at 98 to 99% busy, with more reads in
  flight (15.7 against 15.0 to 15.2).  Each drive command takes longer
  or carries less.
- **A lead: `bio_split_io_at` costs 74% more a READ.**  Same setup as
  t2-r2189 (rsize 256 KiB, `max_sectors_kb` 256, 65 segments), so a
  READ should be one drive command.  More splitting would mean more,
  smaller commands per byte, which would keep the drives busier for the
  same bytes.  It is not measured yet: the run's drive snapshots keep
  sectors and busy time, not the number of commands.

What would decide it, for Mike to choose:
1. **The drives' commands per byte during a READ pass:** the read count
   and sectors from `/proc/diskstats` (fields 4 and 6) before and after,
   and a histogram of request sizes (`block_rq_issue`).  If a 256 KiB
   READ becomes more than one command, find where it splits.
2. **The drives alone on this boot** (round 266's `contrast-565a`, local
   fio): if they read well below 104.69, the drives' state is part of
   it.

## Fourth part: the drives' commands per byte, and the drives alone

Mike, 11 December: "yes, run both: commands per byte and drives alone".
[passes268d.sh](passes268d.sh) `2274`:

1. **t2-r2274:** a READ pass (`read-check.sh`) with
   [cmds.sh](cmds.sh) over 10 s at full rate.  `cmds.sh` reads each
   data drive's reads completed and sectors from `/proc/diskstats`, and
   counts every read request issued to a drive by size (bpftrace on
   `block:block_rq_issue`).  For each drive it gives GB/s, commands a
   second, KiB a command and busy time.
2. **contrast-268a:** the drives alone, round 104's `contrast.sh fio`
   (each drive read locally, direct, 1 MiB, one reader 16 deep, no NFS
   client), with `cmds.sh` over 10 s of it, against round 266's
   contrast-565a (104.69 GB/s, 13.04 to 13.13 a drive).
   `contrast.sh` now takes its log directory from `LOGDIR`, so this run
   writes to `/dev/shm`.

What would decide it:
- **NFS READ at 256 KiB a command, the drives alone at about 104 GB/s:**
  the commands are whole, the drives are well, and the drives' extra
  time a byte under NFS comes from elsewhere: what else the mesh carries
  while they DMA (the 153 GB/s of DMA against the drives' 77).
- **NFS READ at less than 256 KiB a command:** READs are split before
  the drives.  The sizes histogram says into what, and
  `bio_split_io_at`'s callers say where.
- **The drives alone well under 104:** the drives' own state on this
  boot is part of the shortfall.

### Results (fourth part)

`passes268d.sh 2274`, 22:58 to 23:04.  Summaries are in this directory
([passes268d.log](passes268d.log), [read-2274.log](read-2274.log),
`t2-r2274/cmds.txt` and `rq.txt`, and `contrast-268a/cmds.txt`, `rq.txt`
and `summary.txt`).  The full logs are on the client.

| | t2-r2274, NFS READ | contrast-268a, drives alone |
|---|---|---|
| rate | **74.81 GB/s FAIL** (75.88 over the 11 s counted) | **104.48 GB/s** |
| each drive, GB/s | 9.33 to 9.64 | 12.95 to 13.09 |
| each drive, commands a second | 35,602 to 36,769 | 49,383 to 49,951 |
| KiB a command | **256.0** (every command 256 KiB) | **256.0** (every command 256 KiB) |
| drives busy | 97 to 98% | 100% |

- **READs are not split.**  Every read command the drives got in both
  runs was exactly 256 KiB.  So `bio_split_io_at`'s extra cost is
  checking, not splitting, and that lead is ruled out.
- **The drives are well.**  Alone they read 104.48 GB/s: round 266's
  104.69, rounds 264's and 232's 104.67 and 104.71.
- **Under NFS the same 256 KiB command takes about a third longer.**
  At 97 to 98% busy a drive completes about 36,300 commands a second,
  against about 49,800 at 100% alone.  The queue is about as deep
  (15.7 in flight in t2-r2272, 16 for fio), so each command takes about
  430 µs against about 320 µs.  Nothing in the commands differs; what
  differs is what else the host does while the drives DMA: the NIC
  reads the same bytes out (DMA 153 GB/s in t2-r2272, against the
  drives' 104 alone), with nfsd's and the rings' work beside it.
- **This is the contention round 104 measured** with `contrast.sh
  both` (local fio and iperf3 `-Z` at once, no NFS): c3 read the drives
  at 77.34 GB/s with the wire at 38.80, c5 at 60.00 with the wire at
  88.03.  NFS READ needs both at once, and the drives are what slows.

Where that leaves the 81 mark, for Mike to choose:
1. **`contrast.sh both` on this boot:** the drives and the NIC together
   with no NFS.  If they now cap near 77, the ceiling is the host's
   contention under any load, and READ is at it.  If they read well
   above 77 together, NFS adds contention of its own, and the profile's
   TCP send growth (`skb_splice_from_iter`, `xeu_tx_tso`) is where to
   look.
2. **The drives' per-command time under NFS against DMA placement:**
   which memory the drives' DMA writes and the NIC's DMA reads land in,
   and whether the drives' reads and the NIC's sends share the mesh's busiest
   nodes.

## Fifth part: the drives and the NIC together, no NFS

Mike, 11 December: "yes, run contrast.sh both".  [both268.sh](both268.sh):
round 104's `contrast.sh both` as contrast-268b.  The eight drives are
read locally (fio, 1 MiB, one reader 16 deep) while both ports send with
iperf3 `-Z` (16 streams each), no NFS.  `cmds.sh` counts the drives'
commands over 10 s of it.  `contrast.sh` now hands `iperf-tx.sh` its
log directory, and `iperf-tx.sh` keeps its scratch files in `$L`, not
in `/tmp` on the root drive.

What would decide it, against round 104's c3 (drives 77.34 GB/s, wire
38.80) and c5 (drives 60.00, wire 88.03):
- **The drives near or below 77 with the wire near full:** the host's
  contention under any such load caps the drives, and NFS READ is at
  that ceiling.  The 81 mark would need less DMA or memory traffic per
  byte, not less CPU.
- **The drives well above 77 with the wire near full:** NFS adds
  contention of its own.  The profile's TCP send growth is where to look.

### Results (fifth part)

`both268.sh`, 23:10 to 23:11.  Summaries are in this directory
([both268.log](both268.log), `contrast-268b/summary.txt`, `cmds.txt`
and `iperf.out`), and the full logs are on the client.

**contrast-268b: drives 77.54 GB/s with the wire at 38.39 GB/s** (in
the 5 s perf window; iperf3 averaged 29.80 and 29.84 GB/s a port over
its run).  Memory was 122.3 GB/s (1.58 a byte), cache fills 79.7.  This
is round 104's c3 again (17 November: drives 77.34, wire 38.80, memory
1.59 a byte).

| drive | GB/s | commands a second | KiB a command | busy |
|---|---|---|---|---|
| nvme0n1 | 7.46 | 28,441 | 256 | 100% |
| nvme1n1 | 8.88 | 33,856 | 256 | 100% |
| nvme2n1 | 9.12 | 34,778 | 256 | 100% |
| nvme3n1 | **13.07** | 49,851 | 256 | 100% |
| nvme4n1 | 7.68 | 29,291 | 256 | 100% |
| nvme5n1 | 9.06 | 34,550 | 256 | 100% |
| nvme6n1 | 9.30 | 35,479 | 256 | 100% |
| nvme7n1 | **12.96** | 49,435 | 256 | 100% |

- **The hardware measures as it did.**  The drives alone read 104.48,
  against 104.71 on 1 December (contrast-232a, two days before READ
  read 84.32, t2-r2189).  The drives with the wire read 77.54, against
  77.34 on 17 November (c3).  No `both` run was made in December, so
  that comparison is to November only.  Nothing here shows the drives
  or the host's contention getting worse, which points READ's fall from
  84.32 to 75 to 78 at what the code does.
- **This run is not a ceiling for NFS READ.**  iperf3 copies, costing
  1.58 memory bytes a byte against NFS READ's 1.01 (t2-r2272), and the
  wire was well below full.  NFS READ loads the mesh less per byte and
  read 81 to 84 on the same hardware.
- **Under this load the drives slow unevenly,** unlike under NFS READ
  (9.33 to 9.64 each).  nvme3 and nvme7 read at their full 13 GB/s,
  nvme0 and nvme4 at 7.5 to 7.7.  Each drive and each port sits behind
  its own PCI root port (drives at `0000:01` to `0000:71`, ports at
  `0000:a1` and `0000:a4`), so it is not a shared PCIe link; where each
  root port sits on the mesh is not known here.

What would locate it, for Mike to choose: READ held at 84.32 on build
558 with sunrpc FEAD (t2-r2189) on the same hardware.  An A/B of a READ
pass, this kernel's sunrpc and nfsd against the last build that held
81, framed as t2-r2272 was (memory a byte, DMA, drives' commands a
second), would say whether the cost is in those modules, and narrow it
from there.

## Sixth part: pages reused early, N against Y, on 573

Booting another kernel is not an option now (Mike, 11 December:
"installing a new kernel really isn't viable right now"), and
rebuilding build 558's sunrpc FEAD for 573 would mean rebuilding the
whole server stack from about 500 commits back.  So the A/B is of what
can be switched on this boot.  Between the 84.32 GB/s READ (t2-r2189,
3 December) and today's passes, the settled audit differs only in
`svc_reply_tx_volatile`: not audited then, so at its default N, and Y
since 10 December.  `svc_rtc_balance` and `svc_rtc_rebalance_count`
are Y in both, built in now.

Mike, 11 December: "yes, run the N/Y/N/Y framed READ A/B".
[ab268.sh](ab268.sh): round 266's `ab266.sh` on 573, READ only.  Round
186's framed READ pass (`frame.sh`) is taken in turns: N (t2-r2275,
r2277) and Y (t2-r2276, r2278), with min age 0 and discard N throughout.
Each pass records memory a byte, DMA, the drives' reads in flight, the
client's memory and the switch's stats.  The switch is set before each
run's mount, held through the run's `settled.sh apply` by
`EXP_REPLY_TX_VOLATILE`, and put back to Y, the settled setting, after
each run and on any exit.

The record so far: round 205 (builds 552 and 553) N 80.86 to 82.42, Y
78.66 to 80.07.  Round 266 (565) N 77.15 and 77.69, Y 78.21 and 79.00.

What would decide it:
- **N reads 81 or more, Y about 77:** pages reused early costs READ on
  this code, about 13 GB/s of memory against the READ rate, and the
  choice is Mike's.
- **N reads as Y:** the switch is not the cause, and the fall is in code
  with no switch.

### Placement during the A/B

Mike, 11 December: "capture rtc_stats during the next READ pass".  The
first A/B pass accepted 128 connections, not the 32 first assumed.  At
2 or 3 connections a CPU on the 48 CPUs in 8-55, 558's busy-time
rebalance rule, gone since `8df2104de6ac`, could act.
[rtcsnap.sh](rtcsnap.sh) runs beside t2-r2277 (N) and t2-r2278 (Y),
from the load's 20th second.  It takes `rtc_stats` three times 4 s
apart, each CPU's busy over 5 s, and the connection count.  The
summary gives connections a CPU, connections moved, and each CPU's busy
against the connections it holds.  It only reads.  t2-r2276 had ended
before it started.

### Results (sixth part): N against Y

`ab268.sh`, 23:19 to 23:38.  Summaries are in this directory
([ab268.log](ab268.log), [rtcsnap.log](rtcsnap.log), each run's
`frame.txt`, and `rtcsnap-summary.txt` for t2-r2277 and r2278).  The
full logs are on the client.  No new kernel warnings.  On exit the
switch was back at Y and the host at the settled setting.

| run | switch | READ | memory, a byte | memory GB/s | DMA | cache fills | drives' reads in flight | retransmits |
|---|---|---|---|---|---|---|---|---|
| t2-r2275 | N | **79.50 FAIL** | 1.16 | 92.2 | 159.0 | 89.5 | 14.9 | 6 |
| t2-r2276 | Y | **75.26 FAIL** | 1.01 | 75.9 | 150.5 | 84.6 | 16.3 | 0 |
| t2-r2277 | N | **76.34 FAIL** | 1.12 | 85.7 | 152.7 | 84.8 | 15.3 | 6 |
| t2-r2278 | Y | **75.44 FAIL** | 1.02 | 76.7 | 150.9 | 85.8 | 16.0 | 9 |

Server CPUs busy in every pass: rings 18 to 21%, nfsd 15%.

- **N reads a little more than Y, and neither reaches 81.**  N 79.50
  and 76.34 (mean 77.92), Y 75.26 and 75.44 (mean 75.35).  N is ahead
  in both pairs, by 4.24 and 0.90.  N's two passes spread by 3.2,
  wider than the second pair's gap, so how much N gains is not settled
  by two pairs; Y is steady.
- **Pages reused early save what they did:** 1.01 and 1.02 memory
  bytes a byte at Y against 1.12 and 1.16 at N, 9 to 16 GB/s less
  memory.
- **The switch does not explain READ's fall.**  Even N, the setting of
  the 84.32 pass (t2-r2189), reads 76.3 to 79.5 on this code.  At most
  it is part of the gap: about 1 to 4 GB/s of the 6 to 9 lost.  The
  rest is in code with no switch.

**Placement** ([rtcsnap.sh](rtcsnap.sh), t2-r2277 at N and t2-r2278 at
Y, 8 s at full rate):

- 32 NFS connections in every sample, one on each of 32 of the 48 CPUs
  in 8-55, none outside them.  The rebalance moved none in the 8 s (1
  since boot).
- The CPUs holding one were 18 to 27% busy, the others idle.  The
  busiest ring CPU was 32 to 33%.  No CPU was near full.
- "Connections accepted +128" in `ab268.log` counts every connection
  the pass opened (`TcpPassiveOpens`), its setup included, not the 32
  that carry the load.  With one connection a CPU, 558's busy-time
  rebalance rule could not have acted, so its removal in
  `8df2104de6ac` is not a cause.

What is left, for Mike to choose: the server's CPUs are about 80% idle
and the drives are the limit, at about a third longer a command than
alone.  The cost that slows them is in what this code makes the host do
while the drives DMA, not in CPU time or placement.  With no other
kernel to boot, the remaining way to find it on 573 is to rebuild
sunrpc and nfsd from this tree with suspect commits taken out, one
suspect set at a time, and frame a READ pass with each.  Candidates are
the changes to the reply's send path (the profile's TCP send growth:
`skb_splice_from_iter`, `xeu_tx_tso`).

## Seventh part: the S-0 drain counters, segments a command, and a profile at N

Another session listed the send-path changes since 558 and ranked
suspects: A the S-0 drain (`ebaf5c306936`), B placement (`8df2104de6ac`
and three after it), C the head copy (`5ad93ffd6112`), D the rtc pool's
growth, E the recycle default.  Its idea: if the recycle FIFO runs
dry, refills fall back to `alloc_pages_bulk()`, so the pages the drives
and the NIC DMA are more scattered.  `bio_split_io_at` costing more
without splitting would fit that.

Against what this round has already measured:
- **E is out:** `svc_reply_recycle` reads 128.
- **The FIFO does not run dry at Y:** 2,090,747,297 of 2,091,259,048
  pages sent were reused (99.98%, the A/B's stats).  At N the FIFO
  reused 515,634,012 of 515,635,119 kept.
- **B's stated mechanism is not what this boot shows:** `napi_cpus`
  is empty in `rtc_stats`, and in both kernels the work items stay in
  8-55 while the rings' receives run on 0-7 and 56-63.
- **The profile comparison mixed settings:** t2-r2273 ran at Y,
  t2-r2189 at N (its default then).  So part of the TCP-send and
  `bio_split_io_at` growth may be the setting, not the code.

Mike, 12 December: "yes, run both passes".  [passes268e.sh](passes268e.sh)
`2279`:

1. **t2-r2279:** a framed READ at Y with `svc_s0_stats=1` for its
   length (the S-0 drain counters `drain_miss` and the rest, read from
   `rtc_stats` before and after; 0 again after).  Beside it:
   [segs.sh](segs.sh), which counts physical segments for each 256 KiB
   NVMe command (kprobe `nvme_queue_rq`, 10 s at full rate; 1 when its
   16 KiB pages are adjacent, 16 when none are), `rtcsnap.sh`, and the
   recycle and volatile stats.
2. **t2-r2280:** `prof-read.sh` at N, `segs.sh` beside it, to compare
   like for like with t2-r2189.  Y again after, and on any exit.

What would decide it:
- **`drain_miss` well above 0:** S-0 drains are missed, and replies go
  out from another CPU; A stays first.  Near 0 rules A out.
- **Segments a command near 16:** the READ pages are scattered.  If N
  and Y differ, the page source (FIFO against LIFO) matters.
- **t2-r2280's profile against t2-r2189 at the same setting:** the
  stages that still grow are the code's.

**t2-r2279 ran at the wrong setting.**  Build 558 ran at
`svc_reply_tx_volatile` N, the 84.32 pass's setting, and once that was
established the passes compared with 558 were to be at N (Mike, 12
December: "you were supposed to have that at N").  t2-r2279 ran at Y,
the settled value, so its S-0 counters and placement do not compare
with 558.  Its segment count also failed (the probe missed the batched
`nvme_queue_rqs()` path; fixed in `segs.sh`), and so will t2-r2280's,
which started with the old probe.  While the fixed probe was tested, a
64 MiB direct read of nvme0 ran during t2-r2280's profiled pass (about
5 ms of one drive).  [passes268f.sh](passes268f.sh) `2281` repeats
t2-r2279 at N, with the fixed probe, after t2-r2280 ends.

### Results (seventh part): t2-r2279 at Y, t2-r2280 at N

[passes268e.log](passes268e.log); `t2-r2280/stages.txt` and the leaf
lists are in this directory, and the full logs are on the client.

- **t2-r2279 (Y, S-0 counters on): 76.99 FAIL**, 1.03 memory a byte,
  DMA 154.0, 15.6 reads in flight.  S-0 drains over the pass: about
  26.4 M, with **8 misses** (`drain_miss` 8, `drain_recheck_hit` 8,
  `drain_second_win` 1).  Suspect A, the S-0 drain, is ruled out.  The
  segment count caught nothing (old probe).
- **t2-r2280 (N, profiled): 82.07 PASS**, the drives at 10.2 to 10.5
  GB/s each, no new kernel warnings.  This is the first READ pass of the
  boot, at the setting of t2-r2189.

The server a READ, at the same setting as t2-r2189 (µs, counted cycles):

| stage | t2-r2189 N (84.32) | t2-r2280 N (82.07) | change | t2-r2273 Y (78.58) |
|---|---|---|---|---|
| all | 43.46 | 44.45 | +0.99 | 44.31 |
| TCP/IP send | 8.01 | 8.48 | +0.47 | 8.82 |
| block, NVMe, iomap | 3.46 | 3.83 | +0.37 | 3.94 |
| other | 0.21 | 0.75 | +0.54 | 0.28 |
| skb and page free | 3.13 | 2.84 | -0.29 | 2.78 |
| sunrpc (rtc, dispatch) | 4.28 | 4.08 | -0.20 | 3.91 |

Leaves: `skb_splice_from_iter` 1.023, then 1.066 at N, against 1.301 at
Y; `xeu_tx_tso` 0.572, then 0.787 (N), 0.848 (Y);
`svc_reply_recycle_take` 0.448, then 0.385 at N (gone from Y's top);
`bio_split_io_at` 0.145, then 0.250 (N), 0.252 (Y).

- **Most of t2-r2273's TCP-send growth was the setting:**
  `skb_splice_from_iter` is back near t2-r2189's at N.  The
  `bio_split_io_at` growth is the code's: the same at N and Y.
- "other" +0.54 µs may include the 64 MiB fio test read that ran
  during this pass's profile.

## Settled at N again (Mike, 12 December)

"ok, so I think we need to switch settled to N for
svc_reply_tx_volatile": `settled.sh` holds `svc_reply_tx_volatile` at N
on tardis2 again, as everywhere else.  The reason is this round's READs
on build 573.  At N: 79.50, 76.34 and 82.07 PASS (t2-r2275, r2277,
r2280).  At Y: 75.26 and 75.44 in the same A/B (t2-r2276, r2278), and
no Y pass of the boot above 78.58.  The cost is memory: 1.12 to 1.16
bytes a byte sent at N against 1.01 to 1.03 at Y.  t2-r2280 differs
from t2-r2279 (Y, 76.99) in that setting only.  The switch is read as a
connection is accepted, so it takes effect at each pass's mount, after
that pass's `settled.sh apply`.

### Results: t2-r2281, framed READ at N with the S-0 counters

[passes268f.log](passes268f.log), `t2-r2281/`.

- **75.28 FAIL**, DMA 150.6, memory 92.0 GB/s, 1.22 bytes a byte sent
  (above the A/B's 1.12 and 1.16 at N), 15.7 reads in flight, no new
  kernel warnings.  At N this kernel has now read 79.50, 76.34, 82.07
  and 75.28: the spread is wide, and N alone does not hold 81.
- **S-0 drain at N:** about 25.8 M drains, 12 misses (all
  `drain_recheck_hit`).  With t2-r2279's 8 at Y, the S-0 drain is out.
- **Segments a 256 KiB command: 16.00 on every drive, 100%** (2.87 M
  commands in 10 s, about 35,800 a second a drive).  No 16 KiB page of
  a READ is physically next to the one before it.  A direct `fio` read
  of nvme0 from user memory gave 16 as well, so this is the normal
  layout here, not a sign that the FIFO went dry; whether 558 gave
  fewer is not known (no count from it).
- **Placement:** 32 connections on 32 CPUs in 8-55, none moved; those
  CPUs 22-29% busy; rings 19-23% on average, 40% at most.

## Eighth part: a framed READ at 55 s, at N

Mike, 12 December: "keep it at N, do framed for 55s".  t2-r2280's 82.07
was `prof-read.sh`'s pass, which runs 55 s rather than 40 and samples
for 8 s; the plain passes at N read 79.50, 76.34 and 75.28.  Round 254
found sampling lifts nothing, so this separates the length: t2-r2282 is
`frame.sh` (no perf sampling) with `RUNTIME=55`, at the settled setting
(`svc_reply_tx_volatile` N), logs in `/dev/shm/zc-run-logs`, copied to
the client.

### Result (eighth part): t2-r2282, 77.44 FAIL

Framed READ at N, 55 s, no sampling: **77.44 GB/s FAIL**, 1.17 memory
bytes a byte sent, DMA 154.9, 15.3 reads in flight; port a's drives read
9.9 to 10.0 GB/s each at 99% busy, b's 9.2 to 9.3 at 98%.  The length
does not explain t2-r2280's 82.07.  Plain passes at N on build 573:
79.50, 76.34, 75.28, 77.44 (mean 77.14); the profiled one 82.07.

## Ninth part: prof-read.sh again at N

Mike, 12 December: "run prof-read.sh again at N, and actually show the
result of the profile. something has to explain these lower results."
t2-r2283: `prof-read.sh` at the settled setting (N), its stages and
leaves compared with t2-r2280 (82.07, profiled at N) and t2-r2189
(84.32, build 558 at N).

### Result (ninth part): t2-r2283, 75.83 FAIL, and the server's cost a READ is unchanged

`prof-read.sh` at N: **75.83 GB/s FAIL**, drives a 9.5 to 9.6 GB/s
each, b 9.3 to 9.4, no new kernel warnings.

| µs a READ (server, counted cycles) | t2-r2189 558 N 84.32 | t2-r2280 N 82.07 | t2-r2283 N 75.83 |
|---|---|---|---|
| nfsd CPUs | 23.67 | 25.40 | 24.96 |
| rings | 19.79 | 19.05 | 19.33 |
| all | 43.46 | 44.45 | 44.29 |

No stage moves more than 0.3 µs between t2-r2280 and t2-r2283 (the
largest: "other" -0.48, the 64 MiB test read in t2-r2280; softirq
(other) +0.27), and the leaves that change are each under 0.25 µs.
The client too spends less a READ in the slow pass (81.26 µs against
83.66), more of it idle.

So the 8% between the two passes is not CPU time on either host.  The
server does the same work a READ and does fewer of them, and the drives
deliver 9.3 to 9.6 GB/s each instead of 10.2 to 10.5 while busy the
whole time.  The difference is in how long each 256 KiB command takes,
which a cycles profile cannot see.  contrast-268b already showed the
drives at 77.54 GB/s with iperf on the NICs and no NFS at all, against
104.48 alone.

## Tenth part: 5 fio jobs a filesystem

Mike, 12 December: "how many threads are used for READ vs IOPS runs?
might increasing thread count on client slightly help?", then "yes, add
the override and run 5 jobs per port".  READ runs 16 jobs a port, 4 on
each filesystem, iodepth 16, 1 MiB (IOPS: 24 a port, 6 a filesystem,
iodepth 96, 4 KiB); an earlier answer here said 4 a port, wrongly.  So
the small step up is 5 a filesystem: `read-check.sh` takes `JOBS` now,
and t2-r2284 is a framed READ at N with `JOBS=20`.  A diagnostic: 558's
84.32 ran 16.

### Result (tenth part): t2-r2284, 20 jobs a port, 76.76 FAIL

Framed READ at N, `JOBS=20`: **76.76 GB/s FAIL**, 1.15 memory bytes a
byte sent, DMA 153.5, drives' reads in flight 16.2 (against 15.3 to
15.7 at 16 jobs); port a's drives 9.9 GB/s each at 100% busy, b's 9.5
at 98%.  Within the 16-job passes at N (75.28 to 79.50): more client
jobs neither lift the rate nor put many more reads on the drives.

## Eleventh part: each NVMe command's time, NFS against the drives alone

Mike, 12 December: "time each NVMe command under NFS vs drives alone".
[lat.sh](lat.sh) times every 256 KiB command on nvme0-7 from
`block_rq_issue` (the driver is handed it) to `block_rq_complete`, for
10 s at full rate; on an idle nvme0, 1024 commands at depth 16 averaged
313 us.  [lat268.sh](lat268.sh) `2285`: t2-r2285, a framed READ at the
settled setting (N, 16 jobs a port), then contrast-268c, `contrast.sh
fio` (the drives read locally, one reader a drive 16 deep), each with
lat.sh beside it.
