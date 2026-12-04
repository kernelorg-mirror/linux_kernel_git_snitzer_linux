# Round 196: WRITE's write-backs to DRAM

Mike, 25 November: "start round 196 on WRITE's write-backs to DRAM",
after round 195 (`../195-write-depth/README.md`) found the record hold
writes 78.07 to 78.19 GB/s at 1.75 bytes of memory a byte written
against EF5C's 1.60, with copies and cache fills unchanged, and the
memory at 98% of the 140 GB/s it carries with both directions mixed
while nfsd's CPUs are two thirds idle.

## Why a WRITE's data is written back for nothing

1. The NIC's DMA writes a WRITE's payload into a receive-region page.
   It lands in the 32 MiB system cache; DRAM still holds the page's
   old contents, so the lines are dirty.
2. nfsd lends the page to the drive, and the drive's DMA reads it.
   As the NIC's read on the READ side (round 194), that read leaves
   the lines dirty.
3. When the drive completes, the data is on media and the page goes
   back to the region: the data is dead, but only sunrpc knows it.
4. When the cache needs room, the coherence rule makes it write every
   dirty line to DRAM, data already on the drive included.

The write-back is saved only when the NIC writes the page again while
its lines are still cached: the region hands out its free pages last
in, first out, so the page a ring refills with next is the one freed
last.  A line evicted before the drive reads it costs more: written
back, then read from DRAM by the drive.

## Invalidating the pages at completion (Mike's question)

Mike: "can we update the appropriate sunrpc receive-region completion
code to immediately invalidate the associated pages as soon as safely
possible?"

Not with what the CPU has on this mesh.  Round 194's test
(`../194-writebacks/`) found `dc ivac` performed as clean and
invalidate: invalidated dirty lines still went to DRAM (1.84 bytes a
line against 1.83 without), and it costs 4.1 us per 256 KiB, about
8 us a 512 KiB WRITE.  At a WRITE's completion it would write back now
what the cache would write back later, and also the lines the NIC
would have overwritten while cached, which today cost nothing: it can
only add traffic.  That test's lines were dirty in the system cache
after leaving the core's L2, the state a drive-read page is in, so
its result carries over; it has not been run on device-written lines.
A discard that does not write back is X10's question 2 to Xsight
(`../../xeu-rig/XSIGHT-FOLLOWUP.md`), and a drive read that
invalidates (CHI ReadOnceMakeInvalid on the drives' DMA reads, as X10's
question 1 asks for the NIC's) would be a WRITE-side question to add,
through Mike.

What sunrpc does control is how long a page's data stays in flight:
from the NIC's write to the drive's read (the more data waiting at the
drives, the more of it evicted before the read), and from the drive's
completion to the page's next refill (the sooner, the more of it
overwritten while cached).  The round measures both before changing
either.

## The plan

1. **Split the 1.60** (`mesh-w.sh`): one WRITE pass on EF5C with round
   192's mesh counters.  The evictions are the write-backs; memory
   requests less evictions are the DRAM reads, nearly all the drives'
   (the CPU reads only the 6% of records copied); the PCIe beats give
   the NIC's writes and the drives' reads.  Write-backs beyond the
   DRAM reads are lines evicted after the drive's read, written back
   for nothing; the DRAM reads are lines evicted before it.
2. **A page's age**: from the NIC's write (the record's region skbs)
   to the drive's command, to its completion, to the page's return to
   the region and its next refill, against the cache's turnover.
3. Then a change that shortens whichever of those the counters say
   costs the most, judged by memory a byte written beside the region
   and the rate.

## 1. The mesh on both stacks (25 November, 20:00)

`mesh-ab.sh`: `mesh-w.sh` on EF5C (t2-r1690) and on the record hold
(t2-r1691, sunrpc 6526), 8 s of the mesh's counters in each pass's
full-rate seconds, at 64 bytes an event.  The counters were multiplexed
(each live 18 to 36% of the 8 s) and are scaled.

| | t2-r1690 EF5C | t2-r1691 hold | hold less EF5C |
|---|---|---|---|
| WRITE GB/s | 77.83 PASS | 78.17 PASS | +0.34 |
| NIC's writes into the mesh (`rnid_s0_wdata_beats`) | 78.9 | 79.4 | |
| drives' reads (`rnid_s0_rdata_beats`) | 79.3 | 79.8 | |
| memory requests (`hnf_mc_reqs`) | 124.4 | 134.8 | +10.4 |
| evictions, the write-backs (`hnf_slc_eviction`) | 65.0 | 67.7 | +2.7 |
| DRAM reads, requests less evictions | **59.4** | **67.1** | **+7.7** |
| drives' reads from DRAM | 75% | 84% | |
| write-backs after the drives' read (evictions less DRAM reads) | 5.6 | 0.6 | -5.0 |
| NIC's writes overwritten while cached (writes less evictions) | 13.9 | 11.7 | |
| cache fills (`hnf_cache_fill`) | 90.9 | 90.6 | |

- **Most of a WRITE's data is evicted before the drive reads it.**  On
  EF5C three quarters of what the drives read comes from DRAM: the
  data is written back while still needed and read back, two trips
  where a byte that stayed cached would make none.
- **The write-backs of data already on the drive are about 5.6 GB/s
  on EF5C** (0.6 on the hold), 4.5% of the memory's traffic on a
  memory near its ceiling (Mike: "5.6 GB/s on EF5C would be a solid
  savings").  A discard (a CPU invalidate, or a drive read that
  invalidates, X10's question 5) saves those directly, and likely
  more: a line dropped as the drive reads it frees room at once, so
  other WRITEs' data still waiting for a drive is evicted less often
  before it is read.  The counters cannot size that second effect.  An
  eviction of a clean line writes nothing, and if `hnf_slc_eviction`
  counts them the write-backs are fewer and the DRAM reads more.
- **The hold's 10.4 GB/s more is nearly all DRAM reads** (+7.7) and
  the write-backs that go with them (+2.7): with the drives' queues
  deeper, a WRITE's data waits longer before the drive reads it, and
  84% of it is read from DRAM.  No discard recovers that; Mike's
  condition for keeping `a9b19fecebeec` (fix the invalidate) does not
  reach its cost.
- **The cost is time**: from the NIC's write to the drive's read, the
  data outlives the cache (the region holds about 53 MB at EF5C's
  median against the 32 MiB cache).  Step 2, a page's age, measures
  that wait and where it is spent: on the wire, in the receive, in
  nfsd, or queued at the drive.

## 2. A page's age (25 November, 23:35)

`age-w.sh` with `age.bt`, one WRITE pass on EF5C, one region page in
eight.  The probes cost the pass its rate (76.20 GB/s both times, the
borrow probe firing for every segment) and raise the region in use
(median 4,316 pages against about 3,240 untraced): the ages are of a
slower pass and if anything long.

**t2-r1692, the first version, is not used** but for the command time:
it stamped a page's first borrow and cleared it at
`rx_region_page_put`, but a page in use recycles inside page_pool
through the region's stack (inlined, not traceable) and seldom reaches
it, so its stamps ran stale across uses (ages in milliseconds).
t2-r1693 restamps at every borrow and times the reuse from the
command's completion to the page's next borrow.

| t2-r1693 | mean | spread |
|---|---|---|
| borrow to the drive command (B to C) | 147 us | 45% 64 to 128, 46% 128 to 256 |
| the command, start to completion (C to D) | 227 us | 32 to 512, none over |
| borrow to completion (B to D) | **377 us** | 78% 256 to 512, 16% 128 to 256 |
| completion to the page's next borrow | about 280 us at the median | 77% under 512 |

The cache's turnover is its 32 MiB over the fills, 90.9 GB/s in
t2-r1690: **about 370 us**.

- **A WRITE's data is as old as the cache's turnover by the time its
  command completes**, and the drive's read lies somewhere inside the
  command: so much of it is read at an age near or past the
  turnover, as the mesh's 75% of the drives' reads from DRAM says.
- **B to C has two humps, the record's two commands.**  A 512 KiB
  WRITE is two 256 KiB commands (the drives' MDTS), and nfsd starts
  only when the whole record has been read: the first command's first
  page waits for the rest of the record to arrive, about 214 us at a
  connection's 2.4 GB/s (78 GB/s over 32 connections), the second's
  for half of it, plus about 40 us of receive, decode and nfsd (round
  195's gaps).  The humps sit at 128 to 256 and 64 to 128.
- **C to D is the drive's queue**: at about nine commands deep, a
  command waits for the ones ahead of it.
- **Most of the drives' write-backs of dead data happen before the
  page is reused**: 280 us from completion to the next borrow, again
  near the turnover, so a line still cached at the drive's read is
  mostly evicted dirty before the NIC writes the page again (the 5.6
  GB/s).

**What would make the data younger at the drive's read**, each to be
judged by memory a byte written, the region and the rate:

1. **256 KiB WRITEs** (`TWO_WSIZE`, the client's wsize, with the
   window doubled to 20 to keep the bytes in flight): one command a
   WRITE, the record read off its connection in half the time, so the
   first command's data waits about 107 us less before nfsd starts.
   Round 99 took 1 MiB to 512 KiB on the same reasoning and gained
   both rate and memory (77.9 to 78.1 against 74.8 to 75.0, 1.76
   bytes a byte against 1.87 at window 7).  No kernel change.
2. **Submitting the first command before the record's end**: nfsd
   writing a WRITE's first 256 KiB while its second is still arriving.
   A large change in nfsd and sunrpc, for the same ~107 us on the first
   half; only worth it if 1 shows the age matters and 1 costs too much
   in CPU.
3. **A shallower drive queue** shortens C to D, but round 195 found
   the rate in the drives' depth: it trades rate for memory directly.

## 3. 256 KiB WRITEs (25 to 26 November, 23:52 to 00:05)

Mike: "yes, run the 256K wsize A/B".  `ab-wsize.sh`, framed passes
(round 195's `wframe.sh`, `DEPTH=1`) on EF5C in turns: A, the settled
512 KiB at window 10; B, 256 KiB (the client's wsize) at window 20,
the same bytes in flight a target.  The budget stays 8198 pages.

| | t2-r1694 A | t2-r1695 B | t2-r1696 A | t2-r1697 B |
|---|---|---|---|---|
| GB/s | 75.12 RERUN (slow ring) | **78.76** PASS | 75.65 (slow ring) | **78.91** PASS |
| memory GB/s, a byte | 122.8, 1.63 | 123.8, **1.57** | 121.4, 1.60 | 123.1, **1.56** |
| cache fills | 88.8 | 99.3 | 89.6 | 98.7 |
| region in use: median, at most | 4,544, 7,630 | **3,060, 3,388** | 3,722, 6,899 | **3,055, 3,318** |
| drives idle, mean depth | 5.83%, 8.9 | 1.67%, 9.9 | 5.33%, 8.9 | 1.69%, 9.8 |
| 16 or more deep | 7.2% | 27.0% | 6.5% | 27.3% |
| records admitted | 4.82 M | 10.00 M | 4.79 M | 10.20 M |
| window pauses | 2.09 M | 2.71 M | 1.98 M | 2.78 M |
| nfsd CPUs, ring CPUs busy | 27.7%, 19.5% | 43.3%, 21.5% | 27.9%, 19.6% | 44.2%, 21.6% |
| tail drops, the most on a ring | 34,010, 17,763 | 62, 17 | 39,136, 38,711 | 70, 14 |

Both A passes had a ring in the slow state (round 195's), so A is set
beside round 195's clean EF5C passes as well: t2-r1684, 77.70 GB/s at
1.60 a byte, region median 3,239 and at most 3,576, the drives idle
3.27%, nfsd's CPUs 29.6% busy, 429 tail drops; t2-r1690, 77.83 at
1.60.  t2-r1696's check said FAIL for one new kernel line, the xeu
mailbox's `RM message [a1:00.0] send timed out ...
XSL_MSG_GET_LINK_CONFIG failed, error: 110` in the run's setup, known
since t2-r1500 (`../../PORT-DEAD-AFTER-BOOT.md`), both ports answering
after; not the wsize's.

- **256 KiB WRITEs write 78.76 and 78.91**, the most of any pass on
  this rig, against EF5C's clean 77.70 to 77.94 at 512 KiB.
- **With less memory and less of the region**: 1.56 to 1.57 bytes a
  byte written against 1.60, the region's median 3,055 to 3,060
  against 3,239 (-6%) and its peak 3,318 to 3,388 against 3,576
  (-5%).  Where the record hold gained rate by keeping data in flight
  longer, this gains it by the data reaching the drive younger.
- **The drives are kept deeper and nearly never empty** (idle 1.7%
  against 3.3%, 16 or more deep 27% of the time against 6%): each
  WRITE is one command, and a record is ready for nfsd in half the
  time.
- **No ring went into the slow state in either B pass** (62 and 70
  tail drops), while both A passes in this session did.  Two passes
  each do not show the slow state is the wsize's.
- **The cost is CPU**: twice the RPCs, nfsd's CPUs 43 to 44% busy
  against 28 to 30% (about 7 more CPUs of the 48), the rings 21.5%
  against 19.5%; the cache fills rise about 10 GB/s with the memory
  flat, likely the CPUs' own touches of twice the headers and
  replies.  CPU is what WRITEs have to spare (round 195's profile).

**The setting is `common.sh`'s `TWO_WSIZE` 262144 and `TWO_WINDOW`
20, the WRITE pass's shape: Mike's to decide.**  Before keeping it: a
READ pass to show nothing moved (the rsize is not changed, so it
should not), and plain `write-check.sh` passes at the new setting.

## Step 4: the passes at 256 KiB WRITEs

Mike, 26 November: "yes, run the READ pass and write checks at 256K".
`checks-256k.sh` on EF5C at the settled setting, `WSIZE=262144
TARGET_WINDOW=20` given to the checks (`common.sh` unchanged):

| run | pass | GB/s | tail drops (most on a ring) | region median, 99th, at most |
|---|---|---|---|---|
| t2-r1698 | READ | 82.08 PASS | 0 (0) | |
| t2-r1699 | WRITE | 78.79 PASS | 60 (24) | 3,067, 3,288, 3,371 |
| t2-r1700 | WRITE | 78.79 PASS | 44 (14) | 3,052, 3,301, 3,347 |
| t2-r1701 | WRITE | 78.92 PASS | 49 (15) | 3,044, 3,289, 3,362 |

No drive stepped down and no new kernel warning in any.  The READ
reads as before (82.13 on t2-r1685, 82.21 and 82.45 in round 181):
78% of what fio reads from the drives (104.58) and 83% of what
iperf3 carries (98.31).  The WRITEs repeat step 3's B: five passes
at 256 KiB now read 78.76 to 78.92, every one above 78.7, against
EF5C's 77.70 to 77.94 at 512 KiB, with the region's median 6% and
its peak 5 to 6% below; no ring went into the slow state in any of
them.

**Kept (Mike, 26 November: "yes, put the 256K wsize and window 20 in
common.sh"):** `common.sh`'s `TWO_WSIZE` is 262144 and `TWO_WINDOW`
20 on tardis2, so every `write-check.sh` and `read-check.sh` runs
them from here on.

## Step 5: a WRITE profile at 256 KiB

Mike, 26 November: "collect a WRITE profile at 256K to pick the next
round".  Round 195's `wprofile.sh` at the new `common.sh` setting:
t2-r1702, 78.67 GB/s PASS (with the probe), 8 s of `perf record` at
999 Hz, 2,403,594 WRITEs.  mpstat has nfsd's CPUs 43.5% busy (20.9 of
48) and the rings' 17.8% (2.8 of 16); perf's samples overstate them
(36.8 and 10.9 CPUs), so the figures below are scaled by mpstat, and
given a MiB written so that 256 KiB and 512 KiB WRITEs compare.  The
512 KiB profile beside it is round 195's t2-r1689, on the record hold
that was dropped (no EF5C WRITE profile at 512 KiB exists).

| stage, nfsd us a MiB written | 512 KiB (t2-r1689) | 256 KiB (t2-r1702) |
|---|---|---|
| RPC receive (socket) | 40.2 | 54.4 |
| TCP/IP send | 28.3 | 36.9 |
| nfsd WRITE and XDR | 19.4 | 32.4 |
| TCP/IP receive | 26.4 | 29.1 |
| block, NVMe, iomap | 21.2 | 25.7 |
| sunrpc (rtc, dispatch) | 17.2 | 21.8 |
| XFS | 13.3 | 17.9 |
| scheduler, wakeups | 10.5 | 13.4 |
| fh_verify, export, DRC | 4.4 | 7.6 |
| auth and creds | 3.2 | 6.0 |
| everything else | 27.2 | 33.4 |
| **all of nfsd** | **211** | **279** |
| the rings | 40.3 | 38.0 |

nfsd pays a third more a byte (+67 us a MiB) for twice the RPCs; the
rings pay the same.  Of nfsd's samples at 256 KiB:

- **Replies, 16.8%** (`svc_send`): `svc_tcp_combine_sends` 10.8%, the
  loan's release at send 4.5% (`svc_tcp_rx_release_refs` 3.1%,
  `__svc_tcp_rx_reset` 1.5%); `__dev_xmit_skb`, the qdisc's lock, is
  4.8% of nfsd across all sends.
- **TCP's pure ACKs, 7.0%**: 5.5% the window updates
  `__tcp_cleanup_rbuf` sends once a record is read, 1.4%
  `__tcp_ack_snd_check`.  One for each record, so twice as many a
  byte at 256 KiB; the reply that follows 300 us or more later carries
  an ACK of its own.
- **A WRITE's fixed costs:** `fh_verify` 4.5%, the DRC's lookup 2.7%
  (an NFSv3 WRITE is `RC_REPLBUFF`, so every one is searched for and
  inserted), auth 2.0%, the loan table 4.1%, locks about 9% at the
  leaf (`_raw_spin_lock` 3.4%, `_raw_spin_unlock_irqrestore` 3.1%,
  `queued_spin_lock_slowpath` 1.7%).
