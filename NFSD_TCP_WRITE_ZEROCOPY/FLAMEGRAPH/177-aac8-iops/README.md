# Round 177: is sunrpc AAC8 good for 3.75 to 3.81 M IOPS?

Mike, 22 November: "make quick work on determining if sunrpc AAC8 with
nfsd FDC9 are good for 3.75-3.81 IOPS and then that calls into question
commit 8f01273f6cefd as regression point".

Round 175's six runs on sunrpc `AAC8…` with nfsd `FDC9…` (`t2-r1382`
to r1387, the boot before this one) read 3.72 to 3.81 M; the three on
`AE79…` (`t2-r1390` to r1392, this boot), which adds `680f709896fa2`
and `8f01273f6cefd`, 3.44 to 3.64.  Round 176 showed the ceiling's
exact sum (`680f709896fa2`) takes no samples, and its one A/B run on
`AAC8…` on this boot, `t2-r1396`, read 3.70.

`iops-aac8.sh`: three more IOPS runs on `AAC8…`, `t2-r1397` to r1399,
on the modules left loaded, no swap.  If they read 3.75 to 3.81, the
boot is not the cause and `8f01273f6cefd` (the high water from the
exact count) is the suspect; next a sunrpc from the tip without it.

## AAC8 does not hold on this boot

`t2-r1397` read **3.37 M** (14.24 µs of the server's CPU a READ,
replies a pass 1.80, budget exhausted 403k) and `t2-r1398` 3.70
(13.15, 3.16, 938k), with `t2-r1396` 3.70 before them: AAC8, without
either parked-count commit, runs slow and fast on this boot as AE79
did.  So the drop is not `8f01273f6cefd`'s, and the revert is not
built (Mike: "doesn't seem like the revert is needed";
`iops-no8f01.sh` and the worktree `wt-177-no-8f01` are left unused).

## Profiles on this boot against the last boot's fast ones

Mike: "don't you have profile runs from faster runs right? ... Can you
get new profile runs on the 'slow boot' and compare?"  Round 175's
`profile-place.sh` ran six on AAC8 and FDC9 on the boot before,
`t2-r1376` to r1381, 3.68 to 3.77 M, each with its stages, network
paths, leaves, placement and cache counters (the perf data itself was
in `/dev/shm` and went with the crash).  The same script, unchanged,
six runs on this boot after `t2-r1399`: `t2-r1400` to r1405, on the
same xfs (`9A7D…`), sunrpc `AAC8…` and nfsd `FDC9…`.

## The profiles on this boot: no slow run came (`t2-r1400` to r1402)

Cut to three runs (Mike: "do we really need 6 runs? why isn't 3
enough?"): `profile-place.sh` was stopped as `t2-r1402` began, which
then ran to its end with its cache counters.  `compare.sh`, nfsd's
CPUs, a READ:

| run | boot | M IOPS | a / b | server us | replies a pass | budget exhausted | CPUs with 1 / 2 / 3 conns | IPC | L2 refills | LLC read misses | memory-stalled |
|---|---|---|---|---|---|---|---|---|---|---|---|
| t2-r1376 | before | 3.77 | 1.88 / 1.89 | 12.73 | 2.91 | 1147k | 3 / 42 / 3 | 1.241 | 323 | 144 | 30.6% |
| t2-r1377 | before | 3.71 | 1.80 / 1.91 | 13.11 | 2.72 | 843k | 3 / 42 / 3 | 1.236 | 327 | 138 | 29.6% |
| t2-r1378 | before | 3.73 | 1.90 / 1.83 | 13.21 | 3.20 | 964k | 1 / 46 / 1 | 1.226 | 335 | 144 | 30.7% |
| t2-r1379 | before | 3.71 | 1.89 / 1.82 | 13.11 | 2.46 | 956k | 2 / 44 / 2 | 1.246 | 314 | 146 | 30.2% |
| t2-r1380 | before | 3.75 | 1.92 / 1.83 | 12.97 | 2.63 | 869k | 2 / 44 / 2 | 1.250 | 318 | 138 | 29.5% |
| t2-r1381 | before | 3.68 | 1.90 / 1.78 | 13.22 | 2.69 | 942k | 2 / 44 / 2 | 1.228 | 331 | 140 | 30.1% |
| t2-r1400 | this | 3.73 | 1.83 / 1.90 | 13.21 | 3.15 | 851k | 1 / 46 / 1 | 1.221 | 354 | 143 | 29.9% |
| t2-r1401 | this | 3.68 | 1.84 / 1.84 | 13.22 | 3.24 | 1032k | 3 / 42 / 3 | 1.227 | 352 | 141 | 29.3% |
| t2-r1402 | this | 3.64 | 1.79 / 1.85 | 13.54 | 2.63 | 816k | 1 / 46 / 1 | 1.222 | 350 | 140 | 29.2% |

- **All three are fast or near it** (3.64 to 3.73), where the plain
  IOPS runs on this boot, on the same modules, read 3.70, 3.37, 3.70
  and 3.44 (`t2-r1396` to r1399).  So this boot is not slow as such:
  with `profile-place.sh` it runs as the boot before did.
- **`profile-place.sh` has never given a slow run:** 9 of 9 at 3.64 or
  more over two boots.  If half the plain runs on this boot are slow,
  three fast in a row is a 1 in 8 chance, and with round 175's six it
  is less likely still; round 175 already asked whether the counters
  beside the load keep slow runs away, and this makes it likelier that
  they do (perf's sampling interrupts every CPU, which changes when
  the work items run and batch).
- **One difference by boot:** L2 refills 350 to 354 a READ on this
  boot against 314 to 335 before, in every run, at the same LLC misses
  (140 to 143) and stall share.  It costs nothing measurable here.

So a profile cannot catch a slow run, and the slow and fast plain
runs have to be compared from what a plain run records: each CPU's
busy share (`srv-mpstat-w.txt`), the connections' bytes
(`run/ss-server.txt`), the rtc counters and the per-second wire rate.
`t2-r1396` to r1399 are two slow and two fast on the same boot and
modules.

## The plain runs, slow against fast (Mike: "yes, compare the plain slow and fast runs")

From what every plain run records (`rw.tsv`, `run/window.txt`,
`run/summary.txt`, `run/ss-server.txt`, `run/wire-sec.tsv`,
`srv-mpstat-w.txt`, `conn/rtc_stats.delta`), the boot before's six
(`t2-r1382` to r1387, all fast), AE79's three (`t2-r1390` to r1392)
and AAC8's four on this boot (`t2-r1396` to r1399):

| run | sunrpc | M IOPS | replies a pass | send passes a READ | slowest conn a / b MB | max/min a / b | wire GB/s a second (s 10-25) | ring drops a / b | retransmits | nfsd CPUs at 99%+ |
|---|---|---|---|---|---|---|---|---|---|---|
| t2-r1382 | AAC8 | 3.72 | 3.11 | | 947 / 949 | 2.46 / 2.01 | 0.71-0.74 | 1356 / 391 | 281 | 20 |
| t2-r1383 | AAC8 | 3.76 | 3.19 | | 909 / 868 | 2.36 / 3.02 | 0.73-0.76 | 1111 / 4085 | 382 | 31 |
| t2-r1384 | AAC8 | 3.80 | 3.20 | | 945 / 1315 | 2.13 / 2.02 | 0.73-0.76 | 1357 / 4811 | 458 | 30 |
| t2-r1385 | AAC8 | 3.72 | 2.93 | | 905 / 905 | 2.94 / 2.11 | 0.72-0.76 | 549 / 5938 | 519 | 31 |
| t2-r1386 | AAC8 | 3.77 | 3.10 | 0.322 | 1008 / 989 | 2.71 / 2.27 | 0.73-0.75 | 398 / 6803 | 461 | 19 |
| t2-r1387 | AAC8 | 3.81 | 3.19 | 0.313 | 903 / 900 | 2.77 / 2.22 | 0.74-0.77 | 643 / 4817 | 430 | 24 |
| t2-r1390 | AE79 | 3.44 | 2.04 | 0.491 | 841 / 811 | 3.62 / 3.63 | 0.68-0.71 | 2102 / 4022 | 555 | 37 |
| t2-r1391 | AE79 | 3.64 | 2.67 | | 811 / 817 | 2.92 / 3.68 | 0.71-0.73 | 1218 / 5169 | 539 | 30 |
| t2-r1392 | AE79 | 3.54 | 2.29 | | 835 / 837 | 3.11 / 3.09 | 0.69-0.71 | 4705 / 800 | 467 | 34 |
| t2-r1396 | AAC8 | 3.70 | 3.12 | 0.321 | 904 / 912 | 2.81 / 2.91 | 0.71-0.74 | 0 / 733 | 480 | 27 |
| t2-r1397 | AAC8 | 3.37 | 1.80 | 0.555 | 816 / 820 | 3.19 / 3.10 | 0.66-0.68 | 1229 / 5870 | 738 | 26 |
| t2-r1398 | AAC8 | 3.70 | 3.16 | 0.316 | 925 / 1022 | 3.01 / 1.78 | 0.71-0.74 | 1775 / 642 | 233 | 32 |
| t2-r1399 | AAC8 | 3.44 | 2.69 | 0.372 | 604 / 604 | 4.39 / 4.52 | 0.69-0.69 | 938 / 3975 | 376 | 40 |

- **A slow run is slow from start to end:** its wire rate a second
  sits in as narrow a band as a fast run's, only lower.  No dips, no
  stall; the state is set early in the run and holds.
- **Every connection is slower, not a few starved:** in every run 83
  to 88 of the 96 connections are within 25% of the median, and the
  median is about 10% lower in slow runs (1419 to 1425 MB in
  `t2-r1397` and r1399 against 1569 to 1622 in r1398 and r1387).  The
  wider max/min of slow runs is a few more connections at either end.
- **Ring drops and retransmits do not follow it:** `t2-r1385`, fast,
  has 5938 drops and 519 retransmits; `t2-r1399`, slow, 3975 and 376.
- **nfsd's CPUs are saturated in both** (97 to 99% busy on average),
  so the IOPS is the server's CPU a READ: 12.77 to 13.15 µs fast,
  14.14 to 14.24 slow, about 1 µs more.
- **Where the µs goes, in two runs of three: more send passes.**  Each
  READ is one reply sent (`sends` a READ 1.000 in every run), but
  `send_batches` a READ, one `tcp_sendmsg()` pass of `svc_rtc_drain_sends()`
  each (round 172), is 0.313 to 0.322 in the fast runs and 0.491
  (`t2-r1390`) and 0.555 (`t2-r1397`) in the slow ones: 1.5 to 1.8
  times as many passes.  At round 175's 1.57 µs of reply TX a READ
  over about 0.32 passes, a pass is some 5 µs, so 0.17 to 0.24 more
  passes a READ is 0.8 to 1.2 µs, the whole of the difference.
  `t2-r1399` is the exception: 0.372 passes, only 0.05 more, and still
  1 µs dearer and slow.  It has the widest spread of the set, 7
  connections below 0.75 of the median and its slowest at 604 MB, so
  something else, in its connections, is at work there.

So the slow state is mostly less batching of replies: once the work
items drain their sends with fewer replies ready a pass, each READ
pays for more of `tcp_sendmsg()`, the CPUs (already saturated) fall
behind further, and the run stays there.  Under `perf`, whose
interrupts delay every CPU's work items a little, more replies wait
a pass and the runs stay fast, which fits 9 profiled runs of 9 being
fast.  What decides the state at a run's start, and what `t2-r1399`'s
connections were doing, the plain runs do not record: rtc_stats'
placement and the rtc pool's size are only taken in profile runs.

## Placement and the pool's size in plain runs (`iops-placed.sh`)

Mike: "yes, add the placement snapshot and pool counts, then run 3".
`e42662bb92768` "SUNRPC: Report the rtc pools' size in the rtc
counters" (code) adds `pool_rqsts`, `pool_peak`, `pool_grown` and
`pool_shrunk` to rtc_stats, counted where a pool is sized (under
`svc_rtc_mutex`) and freed, nothing on the call path.  `iops-placed.sh`
builds sunrpc from the tip (AE79's code with the counts; round 177
found AAC8 and AE79 slow alike), swaps it in with nfsd `FDC9…`, then
three plain IOPS runs, `t2-r1403` to r1405, each with the whole of
rtc_stats copied at the load's eighth second and 4 s and 8 s on
(`conn/rtc-t0.txt`, `-t4`, `-t8`: reads of debugfs only, no perf),
then the WRITE and READ passes, `t2-r1406` and r1407.

**No passes (Mike, 22 November: "skip the passes, just the 3 runs"):**
`iops-placed.sh` is stopped as `t2-r1405` begins, so `t2-r1406` and
r1407 do not run.  Why none is owed: `e42662bb92768` changes only
`svc_rtc_pool_set_locked()` and `svc_rtc_pool_free()`, which run when
a pool is sized or freed and on no READ's or WRITE's call path, and
WRITEs do not take the rtc path at the settled setting (`rtc_write`
N).  The counts are for this round's diagnosis, and sunrpc
`1A357791FEF63CF6DEB13AC` is left in `updates/` for it.

### The three runs (`t2-r1403` to r1405, 05:28 to 05:38, sunrpc `1A35…`)

| run | M IOPS | a / b | server us | replies a pass | budget exhausted | pool at t0 / t4 / t8 | CPUs with 1 / 2 / 3 conns, t0 / t4 / t8 |
|---|---|---|---|---|---|---|---|
| t2-r1403 | 3.69 | 1.84 / 1.85 | 13.18 | 2.97 | 974k | 768 / 1108 / 1108 | 2/44/2, 2/44/2, 2/44/2 |
| t2-r1404 | 3.69 | 1.84 / 1.85 | 13.18 | 2.99 | 846k | 1132 / 1132 / 1020 | 2/44/2, 2/44/2, 2/44/2 |
| t2-r1405 | 3.58 | 1.82 / 1.75 | 13.59 | 2.50 | 785k | 768 / 768 / 1122 | 2/44/2, 2/44/2, 1/46/1 |

No new kernel warning in any.  Between the snapshots (4 s each):

| run, window | replies a pass | sends | `fallback_pool_empty` | `fallback_conn_full` |
|---|---|---|---|---|
| t2-r1403, t0-t4 / t4-t8 | 3.07 / 3.46 | 14.2M / 15.1M | 889 / 0 | 284 / 184 |
| t2-r1404, t0-t4 / t4-t8 | 3.51 / 3.51 | 15.0M / 15.0M | 0 / 0 | 87 / 76 |
| t2-r1405, t0-t4 / t4-t8 | 2.35 / 2.68 | 13.7M / 14.4M | 50 / 217 | 51 / 257 |

- **Placement does not decide it:** the same 2 / 44 / 2 at the start
  of all three runs, the slower one included; `t2-r1405`'s one move
  (rebalance, at 250 ms in the IOPS setting) came after it was already
  batching less.
- **Nor the pool's size:** it carries over from run to run (768 to
  1132 at a run's start) and grows within seconds, but a call finds it
  empty 0 to 889 times in 4 s against 14 to 15 million replies, and
  `t2-r1405` sat at the floor (768) with only 50 such calls.  1108 to
  1132 rqsts is the size a fast run grows to.
- **The batching is set from the first seconds:** `t2-r1405` sent 2.35
  replies a pass in its first window, against 3.07 and 3.51 in the
  others, and recovered only part of it (2.68) later.

This set had no deep slow run (3.37 to 3.44 before); `t2-r1405` is a
mild one.  What sets the replies ready a pass is when the calls
arrive on each connection, so the next place to look is the client's
side of the same windows.

## The client's side of the same runs (Mike: "look at the client side of those windows")

What a plain run keeps of the client: each connection's TCP state at
the run's end (`run/ss-client.txt`, beside the server's
`run/ss-server.txt`) and each client task's CPU and run-queue wait
over the 10 s window (`run/cli-pidstat.txt`).  Neither is taken a
4 s window, so these are whole runs, not the rtc snapshots' windows.
Bytes a data segment sent is how many calls (or replies) a segment
carries; fio's and the kworkers' (rpciod, xprtiod) `%CPU` and `%wait`
are summed over their tasks:

| run | M IOPS | replies a pass | client bytes a segment | client RTT ms | server bytes a segment | server RTT ms | fio %CPU / %wait | kworkers %CPU / %wait |
|---|---|---|---|---|---|---|---|---|
| t2-r1384 | 3.80 | 3.20 | 765 | 0.167 | 5064 | 0.119 | 1834 / 5566 | 4936 / 13600 |
| t2-r1386 | 3.77 | 3.10 | 771 | 0.161 | 5032 | 0.127 | 1817 / 5459 | 4922 / 13752 |
| t2-r1387 | 3.81 | 3.19 | 762 | 0.152 | 5060 | 0.110 | 1846 / 5600 | 4949 / 13909 |
| t2-r1396 | 3.70 | 3.12 | 753 | 0.159 | 5079 | 0.144 | 1808 / 5352 | 4879 / 13045 |
| t2-r1398 | 3.70 | 3.16 | 767 | 0.170 | 5045 | 0.149 | 1797 / 5302 | 4804 / 12629 |
| t2-r1403 | 3.69 | 2.97 | 777 | 0.157 | 4947 | 0.167 | 1835 / 5422 | 4908 / 13307 |
| t2-r1404 | 3.69 | 2.99 | 773 | 0.149 | 4954 | 0.123 | 1816 / 5434 | 4849 / 13268 |
| t2-r1390 | 3.44 | 2.04 | 1417 | 0.186 | 4801 | 0.164 | 1699 / 4889 | 4540 / 11389 |
| t2-r1392 | 3.54 | 2.29 | 775 | 0.187 | 4933 | 0.196 | 1752 / 5011 | 4682 / 11686 |
| t2-r1397 | 3.37 | 1.80 | 783 | 0.206 | 4810 | 0.167 | 1697 / 4617 | 4540 / 11350 |
| t2-r1399 | 3.44 | 2.69 | 770 | 0.157 | 4923 | 0.119 | 1716 / 4927 | 4606 / 11457 |
| t2-r1405 | 3.58 | 2.50 | 785 | 0.190 | 4830 | 0.140 | 1776 / 5296 | 4766 / 12840 |

- **The client sends its calls as it always does:** 753 to 785 bytes
  a segment, a few calls each, in fast and slow runs alike (`t2-r1390`,
  1417, packs more, and is slow).  A slow run's calls do not come in
  smaller bunches.
- **The client is less busy in slow runs, and waits less for a CPU:**
  fio 1697 to 1776% against 1797 to 1846, the kworkers 4540 to 4766%
  against 4804 to 4949, their run-queue wait 11350 to 12840% against
  12629 to 13909.  It is waiting on the server, not the other way.
- **The server packs fewer bytes a reply segment** (4801 to 4933
  against 4947 to 5079), as fewer replies a pass would, and the
  client sees a longer RTT in four of five slow runs (0.186 to 0.206
  ms against 0.149 to 0.170), the server answering later.

So the slow state is on the server: the same calls arrive, nfsd's
CPUs are saturated in both, and the server drains its replies with
fewer ready a pass, which costs it about 1 µs a READ more.  The client
neither causes it nor shows its start.  What sets it in a run's first
seconds is in when the server's work items run against when calls
arrive, which a profile changes (9 of 9 profiled runs fast); a
histogram of replies a drain pass and of the time from a call's
arrival to its work item's run, from tracepoints and not from
sampling, is the least disturbing way left to see it.

## Histograms from tracepoints (`rtc-hist.bt`, `iops-hist.sh`)

Mike: "yes, set up the tracepoint histograms and run 3".  `rtc-hist.bt`
(bpftrace 0.26): from the kernel's workqueue tracepoints, for the two
rtc work functions only (`svc_rtc_work`, `svc_rtc_work_alt`, matched by
address), the time from a connection's work being queued to its run
and the run's length; from an `fexit` on `svc_rtc_drain_sends()`, its
return value, the replies each drain pass sent.  No sampling.  It is on
only in three windows of 1 s, about the load's seconds 9, 13 and 17,
so a run's first seconds, where its state is set, are never traced;
every work item's run is counted too in each window, to check the
filter.  `iops-hist.sh`: three plain runs, `t2-r1406` to r1408, on the
modules left loaded (sunrpc `1A35…`, nfsd `FDC9…`), with the rtc_stats
snapshots as before; no passes.

### The three runs (`t2-r1406` to r1408, 06:16 to 06:26): all slow

| run | M IOPS | server us | replies a pass (rtc_stats, run) |
|---|---|---|---|
| t2-r1406 | 3.23 | 15.06 | 2.05 |
| t2-r1407 | 3.15 | 15.44 | 1.85 |
| t2-r1408 | 3.12 | 15.59 | 1.80 |

No new kernel warning.  **The tracing pushes runs slow**, where perf
kept them fast: its probes are attached from the load's fifth second
to its seventeenth and cost something at every hit, the windows' own
2.58 to 2.93 M replies a second against about 3.6 M untraced.  So the
histograms show the slow state, with no fast run to set them against.
What they show (`$L/t2-r140[678]/conn/rtc-hist.txt`):

| run, window | replies a second | drain calls empty | replies a non-empty pass | passes of 1 / 2-3 / 4-6 / 7+ |
|---|---|---|---|---|
| t2-r1406, 1 / 2 / 3 | 2.87 / 2.80 / 2.81 M | 51 / 44 / 44% | 2.04 / 1.79 / 1.79 | 63/17/17/2, 69/17/12/2, 69/17/12/2% |
| t2-r1407, 1 / 2 / 3 | 2.93 / 2.74 / 2.58 M | 58 / 40 / 21% | 2.39 / 1.67 / 1.26 | 54/17/26/2, 70/18/11/1, 81/17/2/0% |
| t2-r1408, 1 / 2 / 3 | 2.92 / 2.78 / 2.64 M | 57 / 43 / 27% | 2.32 / 1.74 / 1.36 | 56/18/23/3, 69/19/11/2, 78/18/3/1% |

- **The replies a pass come in two modes:** a pass sends one reply,
  or 4 to 6; 2 and 3 are fewer than either (17 to 19% together).  Less
  batching is the 4-to-6 mode going away: 23 to 26% of passes in the
  first windows, 2 to 3% in the last, the single-reply passes rising
  from 54-56% to 78-81%.
- **Half of all drain calls find nothing to send** in the first
  windows (51 to 58%), a quarter in the last: a call returns 0 when
  its connection's queue is empty; the fewer the replies a pass, the
  fewer such empty calls.
- **A connection's work waits about 30 µs from queued to run** (the
  median in the 16-32 µs bucket) **and runs about 16 µs**, both a
  little longer as the batching falls (to about 34 and 18 µs); a work
  item runs once a READ (2.6 to 2.9 M runs a second for as many
  replies).
- **Within a traced run the batching decays window by window**, to
  1.26 to 1.36 replies a pass; the untraced `t2-r1405` went the other
  way (2.35, then 2.68).  The decay may be the tracing's.

So the slow state is the loss of the passes that send 4 to 6 replies
together.  That is the next thing to count in fast and slow runs both,
and a trace too costly for them to stay fast cannot: the cheaper way
is a counter like `send_batches` itself, a per-CPU count of the passes
by replies sent (1, 2-3, 4-6, 7 and more) and of empty drain calls in
rtc_stats, which costs one per-CPU add a pass, as `send_batches` does,
and is read in the snapshots of every plain run.

## The drain passes counted in plain runs (`iops-drain.sh`)

Mike: "yes, add the pass counters and run 3".  `8be1170c5b9cd`
("SUNRPC: Count the rtc drain passes by replies sent") counts every
call of `svc_rtc_drain_sends()` per CPU in one of five buckets by the
replies it sent, `drain_0` (the queue was empty, which `send_batches`
does not count), `drain_1`, `drain_2_3`, `drain_4_6` and `drain_7_up`,
kept outside `struct svc_rtc_stats` so nfsd FDC9 loads unchanged
(sunrpc `B531D540C3A541B00082DC1`, the build refused on any export's
version changing).  No passes: it only counts, as the pool counts
did.  The three runs are round 174's `iops.sh`, with rtc_stats copied
at the load's eighth second and 4 s and 8 s later; the figures are
from second 8 to 16 (each 4 s half within 0.6 points of it).

| run | IOPS | replies a pass | passes of 1 / 2-3 / 4-6 / 7+ | drain calls empty |
|---|---|---|---|---|
| t2-r1409 | 3.39 M | 2.31 | 56 / 23 / 14 / 7% | 57% |
| t2-r1410 | 3.56 M | 2.88 | 48 / 21 / 18 / 13% | 66% |
| t2-r1411 | 3.41 M | 2.31 | 57 / 23 / 13 / 7% | 58% |

- **The counters cost nothing seen:** the runs read 3.39 to 3.56 M,
  inside this boot's spread of plain runs (3.37 to 3.70), and the
  replies a pass (2.31 to 2.88) fall where the plain runs' did
  (slow 1.8 to 2.7, fast 3.0 to 3.2).  No run of the three was one of
  this boot's fast ones (3.64 and more).
- **The faster run is the one with more large passes:** `t2-r1410`'s
  passes of 4 and more are 31% against 20 to 21%, and its single
  replies 48% against 56 to 57%, with 2-3 about the same.  Untraced,
  there are passes of 7 and more too (7 to 13%), which the trace
  scarcely saw (0 to 3%).
- **The share is fixed for the whole run:** each run's two 4 s halves
  agree to within 0.6 points, so a run settles in one state early and
  stays in it, as the plain runs' per-second rates said.
- **Empty drain calls go with batching, not against it:** 66% in the
  faster run, 57 to 58% in the other two, as in the trace (fewer
  empty calls as the batching fell).

So the counters show the state in plain runs at no cost.  What sets a
run's state early and keeps it there is still open; a fast run's
figures (3.64 and more) are still to be seen with these counters.

## The drain passes per connection (`iops-conn.sh`)

Mike: "split the counts per connection and run 3".  `bf7f6b82e238d`
("SUNRPC: Count the rtc drain passes per connection") keeps the same
five counts in each connection's work item, in a wrapper private to
`svc_xprt.c` (no export changed, nfsd FDC9 loads as it is), and
rtc_stats prints a `conn <peer> cpu <n> drain <0> <1> <2-3> <4-6>
<7+>` line for each.  sunrpc `B350AFBFD6369962FC33880`; the figures
are from the load's second 8 to 16.  A connection is matched to its
mount by its local address in the run's `ss-server.txt` (each mount
has its own server address, .231 to .234 on each port); `ss` names
the peers' ports by service and a client port can appear on two
mounts, so a mount's count of connections reads 10 to 14 for 12.

| run | IOPS | replies a pass | connections batching (4+ in 10% of passes or more) | mounts seen batching (of 8) |
|---|---|---|---|---|
| t2-r1412 | 3.21 M | 1.56 | 24 | 2, partly (23%, 38%) |
| t2-r1413 | 3.36 M | 1.97 | 36 | 3 (76 to 94%) |
| t2-r1414 | 3.54 M | 2.64 | 60 | 4 (65 to 95%) and one at 17% |

Share of each mount's passes that send 4 replies or more:

| mount | t2-r1412 | t2-r1413 | t2-r1414 |
|---|---|---|---|
| 192.168.0.231 | 23% | 1% | 17% |
| 192.168.0.232 | 1% | 1% | 65% |
| 192.168.0.233 | 0% | 76% | 94% |
| 192.168.0.234 | 1% | 1% | 1% |
| 192.168.1.231 | 38% | 5% | 1% |
| 192.168.1.232 | 1% | 94% | 95% |
| 192.168.1.233 | 2% | 90% | 93% |
| 192.168.1.234 | 3% | 4% | 1% |

- **Batching goes by mount.** Nothing is configured per mount: every
  mount is the same, and "batching" here is what a mount is seen to
  do in a run.  A mount's twelve connections batch together or not
  at all: a batching mount sends 4 replies or
  more in 65 to 95% of its passes (about 5 replies a pass), the
  others in about 1% (1.4 a pass).  Which mounts batch differs from
  run to run, and it holds for the run (`t2-r1413`'s 96 connections
  are in the same state in both 4 s halves; 12 flip in each of the
  other two).
- **The run's rate follows how many mounts batch:** about 2, 3 and 4
  to 5 of the eight, for 3.21, 3.36 and 3.54 M.  A batching mount
  also carries more READs than the others: 15 to 25% more bytes
  received on the client (the client's side, below; an estimate from
  the server's buckets, 2.6 to 4.6 M replies a mount, was too coarse
  to show it), in a fifth to a third of the server's passes.
- **A batching connection's drain calls are mostly empty** (66 to 83%
  against 24 to 26%).
- **A CPU's two connections are not tied:** with more mounts batching
  there are more CPUs with both connections batching (1, 8, 19).
- **The cost of the counts:** these runs sit on the line the plain
  runs without counters made between rate and replies a pass
  (`t2-r1397`, 3.37 at 1.80; `t2-r1390`, 3.44 at 2.04): what made
  `t2-r1412` slow is the fewest batching mounts yet.

So what makes a run fast or slow is how many mounts fall into
batching, which each does or does not early in a run and keeps to,
though all eight are set up alike.  The server's side of a mount is its twelve
connections, which nothing on the server ties together; the client's
side is the mount's own RPC client and its fio jobs.  That is where
to look next: what differs on the client between a mount whose
requests arrive in bursts and one whose requests arrive one by one.

### The client's side of the mounts

From each run's `ss-client.txt` (at the end of the load; a client
connection's peer is its mount's server address) and `cli-fio-cpu.txt`
(each fio thread's CPU a second; the 24 threads of a port's fio are in
its job file's order, six a mount, all free over the port's 24 CPUs,
0-23 for port a and 24-47 for b):

| | batching mounts | the others |
|---|---|---|
| MB received a connection | 1529 to 1719 | 1229 to 1416 |
| KB a data segment received | 4.89 to 5.21 | 4.11 to 4.47 |
| bytes a data segment sent | 739 to 770 | 777 to 855 |
| a fio thread's %CPU (of it, run-queue %wait) | 18.2 to 19.8 (51 to 62) | 15.8 to 17.0 (45 to 52) |

`t2-r1412`'s two partial mounts (0.231, 1.231) are among the batching
here; `t2-r1413`'s 1.234, which the server saw batch in 4% of its
passes, reads as batching on the client (1605 MB, 18.4%) and is left
out; rtt, cwnd and the queues at the end of the load do not part them.

- **A batching mount is a faster mount:** with every fio job at
  iodepth 96, more READs means each one completes sooner.  Its
  replies arrive packed (5 KB a segment against 4.2 to 4.4), as sent
  together, and its fio threads use more CPU, in more of which they
  wait to run: they are busier, not starved.
- **Its requests go out in smaller segments** (750 against 830
  bytes), so it is not the client sending them in bursts that makes
  the server batch.

What starts a mount batching, and why it keeps on, is still open: the
two sides only show the state once it holds.

## Perf on the server, and the profile runs done again (`t2-r1415` to r1419)

Mike: "yes, run 3 with perf on the server", then, of the first such run
being slow, "do the exact work the earlier 9 out of 9 fast profile runs
did!" and "you don't need to put the exact sunrpc back.. we need the
per connection counters".  All on sunrpc `B350…` (`bf7f6b82e238d`'s
per-connection counts) and nfsd FDC9; rtc_stats copied at the load's
fourth second (before perf) and on.  The share of each mount's passes
with 4 replies or more, window by window:

- **`iops-perf.sh`** (`t2-r1415`, r1416): round 174's `iops.sh` with
  the profile runs' `perf record -a -g` at 999 Hz and `perf stat -a
  -A` from the load's eighth second for 8 s, but perf's data written to
  the run's directory on disk, not `/dev/shm`, and without
  `profile-y.sh`'s `settled.sh apply`; stopped after r1416 for the
  exact runs.
- **`profile-place.sh` as it is** (`t2-r1417` to r1419), with
  `profile-y.sh` given `SUNRPC_SV=` and `RTC_SNAP=1` (`7f98daf1a498c`;
  unset, both run as before).  The nine fast profile runs were all on
  sunrpc AAC8.  On the way a swap to AAC8 (`profile-aac8.sh`, stopped
  once Mike said the counts were wanted) had already run; B350 was put
  back from `iops-conn.sh`'s stack before these runs.

| run | how | IOPS | replies a pass before perf / with it | mounts batching before perf / with it / after |
|---|---|---|---|---|
| t2-r1415 | iops-perf | 3.37 M | 2.01 / 2.03 | 3 / 3 / 4 (1.231 from s16) |
| t2-r1416 | iops-perf | 3.32 M | 1.49 / 1.81 | 1 / 1, then 4 in perf's second 4 s / 4 |
| t2-r1417 | profile-place | 3.71 M | 2.53 / 3.49 | 4 / 6 (0.233 and 1.231 as perf began) |
| t2-r1418 | profile-place | 3.38 M | 2.02 / 2.02 | 3 / 3 |
| t2-r1419 | profile-place | 3.43 M | 2.13 / 2.33 | 3 / 4 (1.232 as perf began) |

- **The profile runs are not fast on B350:** one of three, where the
  same scripts on AAC8 were nine of nine (three of them on this boot,
  `t2-r1400` to r1402, 3.64 to 3.73).  What differs is the sunrpc:
  AE79's code and the counts against AAC8, so perf's making AAC8's
  runs fast says nothing of B350's.
- **Perf can tip a mount into batching, not every time:** a mount
  joined as perf began in `t2-r1417` and r1419, three in its second
  half in r1416, none in r1415 and r1418; a mount that batches keeps
  on after perf stops, and no mount left batching in any window.
- **Mounts also join mid-run without perf** (`t2-r1415`'s 1.231 after
  it), so a mount's state is not set at the start of a run only: it
  can fall into batching at any time and stays there.
- **The fourth mount of each port never batches:** over the eight runs
  with the per-connection counts (`t2-r1412` to r1419, a mount
  batching at 40% of its passes or more in the run's last window),
  192.168.1.232 batched in 7, 1.233 in 6, 0.232 in 5, 0.233 in 4, 0.231
  and 1.231 in 3, and 0.234 and 1.234 in none.  Those are the mounts
  of `/hs/nvme3` and `/hs/nvme7`, the last mounted on each port and the
  fourth section of each port's fio job file.  The fastest runs had six
  of eight batching: a run may be capped by the two that never do.

Next: what the two .234 mounts have in common that the others lack (the
drives behind them, the order they are mounted and connected in, where
their connections are placed, the client's side of them).

## The second and fourth mounts swapped (`iops-swap.sh`, `t2-r1420` to r1422)

Mike: "look at what the two .234 mounts have in common, switch .234
order with .232?".  A mount's place in its port's list sets its server
address (.23<n>), the order it is mounted in, its export's fsid and
its fio section all at once.  Nothing else in the runs so far sets the
.234 mounts apart: their connections are placed over the same CPUs as
the others' and accepted among them, and their drives read about as
much as the others'.  So `nfs4k.sh` takes `NFS4K_FS_A` and
`NFS4K_FS_B` (`c52fb4729ca41`; unset, the drives in turn as before),
and port a mounted `/hs/nvme0 /hs/nvme3 /hs/nvme2 /hs/nvme1`, b
`/hs/nvme4 /hs/nvme7 /hs/nvme6 /hs/nvme5`: nvme3 and nvme7 from .232,
nvme1 and nvme5 from .234.  Plain runs on B350, rtc_stats at the
load's seconds 4, 8 and 16; the share of passes with 4 replies or
more, seconds 8 to 16:

| mount | drive | t2-r1420 (3.28 M) | t2-r1421 (3.40 M) | t2-r1422 (3.52 M) |
|---|---|---|---|---|
| 192.168.0.231 | nvme4 | 6% | 87% | 92% |
| 192.168.0.232 | **nvme7** | 1% | 6% | 3% |
| 192.168.0.233 | nvme6 | 1% | 93% | 72% |
| 192.168.0.234 | nvme5 | 1% | 72% | 1% |
| 192.168.1.231 | nvme0 | 1% | 85% | 2% |
| 192.168.1.232 | **nvme3** | 1% | 1% | 1% |
| 192.168.1.233 | nvme2 | 1% | 91% | 88% |
| 192.168.1.234 | nvme1 | 1% | 1% | 86% |

- **It is the drives, not the place:** a .234 mount batched for the
  first time (nvme5 in `t2-r1421`, nvme1 in r1422), and nvme3 and
  nvme7 did not at .232, the place that batched in 5 and 7 of the 8
  runs before.  nvme3 and nvme7 have now not batched in 11 runs.
- `t2-r1420` had no mount batching at all, 1.36 replies a pass, and
  read 3.28 M.

What sets the two drives apart is not in what can be read at rest.
All eight are the same DapuStor model and firmware, at PCIe 32 GT/s x4
each on a root port of its own, none NUMA-bound, with the same queue
settings (no scheduler, 1023 requests, 256 KiB, write through), the
same health (0% used, no media errors, 32 to 44 C), the same XFS (64
AGs, the same mount options) and the same twelve 512 MiB files fully
allocated.  The one count where they lead is the extents in the six
files a mount reads: nvme3 5202 and nvme7 4781 against 3858 to 4646
for nvme1, 2, 4, 5 and 6, but nvme0's 5039 is near nvme3's and nvme0
batched in 4 of 11 runs.

Next: what each drive does in a run, which the runs do not record
(`twoport.sh` keeps only sectors and busy time a drive): the reads
completed and their time from `/proc/diskstats` a second, for each
drive's read latency beside its mount's batching.

## Each drive's reads a second (`iops-disk.sh`, `t2-r1423` to r1425)

Mike: "yes, add the per-drive diskstats and run 3".  The drives in their
usual order (nvme3 and nvme7 from .234), on B350; beside the
per-connection counts, each data drive's `/proc/diskstats` line once a
second for 24 s from the load's second second (`conn/diskstats.txt`):
reads completed, their time, in flight.  Seconds 8 to 16:

| run | IOPS | drive (mount) | batching | drive's k reads/s | mean read latency | in flight |
|---|---|---|---|---|---|---|
| t2-r1423 | 3.59 M | nvme1, 2, 4, 5, 6 | 61 to 94% | 429 to 481 | 138 to 139 us | 62 to 68 |
| | | nvme0 (1.231) | 3% | 409 | 55 us, 139 from s15 | 24 |
| | | nvme3, nvme7 | 1% | 384, 396 | 55 us | 20, 21 |
| t2-r1424 | 3.39 M | nvme2, 4, 6 | 71 to 88% | 464 to 503 | 137 to 138 us | 60 to 66 |
| | | nvme0, 1, 3, 5, 7 | 1 to 2% | 373 to 428 | 55 us | 20 to 25 |
| t2-r1425 | 3.40 M | nvme0, 2, 4, 6 | 70 to 93% | 458 to 488 | 138 us | 63 to 68 |
| | | nvme1, 3, 5, 7 | 1 to 6% | 384 to 395 | 55 us | 21 to 28 |

- **A drive is in one of two states, and its mount batches in the
  slower one:** a mean read of 55 us with about 20 reads in flight, or
  137 to 139 us with 60 to 68, nothing between, second by second.  In
  the second a drive completes more reads (430 to 500 thousand a
  second against 370 to 430), and every drive in it is a batching
  mount's, every drive at 55 us a mount that does not batch.
- **A drive's change is its mount's:** nvme6 went from 56 to 140 us in
  `t2-r1423`'s fifth second as its mount went from 1 to 46 to 94%;
  nvme4 from 56 to 91 to 138 in r1425's third to fifth as its mount
  went from 1 to 55 to 93%; nvme0 to 139 in r1423's fifteenth second,
  after the window its batching is counted in.  No drive came back.
- **nvme3 and nvme7 were at 55 us throughout all three runs,** as
  their mounts never batched.

So the fast state is one in which more of a mount's READs wait at its
drive (three times as many) and complete together: its replies are
ready together and go out in one pass, and the server's CPUs carry
more READs.  A drive at 55 us with 20 in flight is not at its limit
(the same drives give 500 thousand a second at 138 us), so in that
state the mount's other READs (each mount keeps 576 outstanding, six
fio jobs at 96) wait somewhere before the drive: on the server, in its
receive path, or in the client.

Next: each drive alone, with fio on the server reading its kept files
at the same set depths (16 to 128), for its read latency against reads
in flight: whether nvme3 and nvme7 answer as the other drives do when
given the same depth (below: they do).

## Each drive alone, at set depths

The depth at a drive is not set by anything: every mount has the same
576 READs outstanding from the client, and a drive's reads in flight
are what the server has handed it (its reads a second times its
latency).  `iops-local.sh` gives every drive the same depths: local
fio on the server, no client connected, each drive alone, 4 jobs
reading its kept f-* files (those the NFS runs read) at 4 KiB, total
depth 16 to 128, ramp 2 s and 8 s counted, with the drive's diskstats
read as `disk.sh` reads them over NFS.  Results in
`/var/tmp/zc-run-logs/r177-local/`.

All eight drives give the same figures, nvme3 and nvme7 included
(the range over the eight):

| depth | k reads/s | read, diskstats | in flight | fio clat mean / p99 |
|---|---|---|---|---|
| 16 | 278 to 280 | 53 us | 14.8 to 14.9 | 55 / 82 to 83 us |
| 24 | 510 to 512 | 55 us | 27.9 to 28.0 | 57 / 92 to 93 us |
| 32 | 537 to 539 | 55 us | 29.5 | 57 / 93 us |
| 48 | 883 to 887 | 57 us | 50.5 to 50.8 | 62 to 63 / 104 to 105 us |
| 64 | 989 to 993 | 58 us | 57.2 to 57.4 | 62 / 105 to 106 us |
| 96 | 1206 to 1359 | 61 to 71 us | 82.5 to 87.7 | 81 to 92 / 134 to 153 us |
| 128 | 1330 to 1398 | 61 to 62 us | 80.9 to 86.1 | 89 to 93 / 142 to 144 us |

- **nvme3 and nvme7 are no different from the other drives.**  Given
  the depth, they answer as the rest do.
- **The 138 us state over NFS is not the drive's latency at that
  depth.**  At 57 in flight every drive reads in 58 us and does about
  990 thousand a second; over NFS, at 60 to 68 in flight, a drive read
  in 138 us and did 430 to 500 thousand.  diskstats counts a read from
  its submission to the block layer's completion of it, so the other
  80 us are on the server's side of the drive: between the drive
  posting the completion and the CPU that takes its interrupt finishing
  the request (the interrupt or its softirq waiting on a busy CPU, say).
  Not yet measured.
- **The 55 us state is the drive's own latency** at about 20 in flight.
- The in flight figures are near, not at, the set depth (27.9 at 24,
  29.5 at 32, 81 to 88 at 96 and 128); four jobs at depth/4 do not
  keep every slot full.  The figures stand as a drive's latency
  against what it held.

So what sets a mount's state is on the server: where its drive's
completions are taken, and how soon.  The next step is to find which
CPUs take each drive's completion interrupts during an NFS run, how
busy they are, and how long a completion waits, in both states.

## A drive's completion interrupts

`iops-irq.sh`: three runs as `iops-disk.sh`'s, on the same B350 and
FDC9, with each drive's interrupts CPU by CPU and `/proc/softirqs` a
second into `conn/irq.txt`.  Each drive has one queue a CPU
(`nvme<d>q1` to `q64`, q0 the admin queue, not counted), so a read
completes on the CPU that submitted it.  Seconds 9 to 17 of the load
(interrupts per read is the drive's interrupts over its reads
completed):

| run | IOPS | drives at 138 us | their interrupts per read | drives at 55 us | their interrupts per read |
|---|---|---|---|---|---|
| t2-r1426 | 3.46 M | nvme1, 2, 4, 5 | 0.15 to 0.16 | nvme3, 6, 7 | 1.00 |
| t2-r1427 | 3.39 M | nvme0, 5, 6 | 0.14 to 0.15 | nvme1, 2, 3, 4, 7 | 1.00 |
| t2-r1428 | 3.36 M | nvme0, 2, 4 | 0.14 to 0.16 | nvme1, 3, 5, 6, 7 | 1.00 |

nvme0 in r1426 changed state in the window (0.75).  Its seconds, and
those of nvme5 in r1427 (us a read / interrupts a read):

    t2-r1426 nvme0: 55/1.00 ... 56/1.00 72/0.81 138/0.17 138/0.17 ...
    t2-r1427 nvme5: 56/1.00 56/0.99 56/1.00 56/0.99 136/0.17 138/0.15 ...

- **The two states are one interrupt a read and one for six or seven
  reads.**  The drives do not coalesce (feature 0x08 is 0), so in the
  138 us state completions wait in the completion queue until an
  interrupt is taken, and one interrupt ends six or seven reads.  That
  is the 80 us a read the drive's figures show over NFS and not alone.
- **It is the batching:** six or seven reads ended together are six
  or seven replies ready together, the about five replies a pass of a
  batching mount's drain.  The latency, the interrupts and the replies
  a pass change in the same second, and do not change back.
- **Not which CPUs, nor how busy:** in both states a drive's
  interrupts are spread over 10 to 12 CPUs at about 9% each, every one
  of them 98 to 100% busy (`srv-mpstat-w.txt`).  The BLOCK softirq
  counted nothing: completions end in the hard interrupt.
- nvme3 and nvme7 were at one interrupt a read in all three runs, as
  in every run before.

Open: why an interrupt is taken late, or once for several completions,
in one state and on time in the other, and why the late state holds
once in.  The next measure is how long a completion waits for its
interrupt, and what the CPU is doing meanwhile (with interrupts off,
or in another interrupt), in both states.

## The completion trace, stopped

`cq-wait.bt` (`iops-wait.sh`, t2-r1429) traced every command and every
completion, about 7 million events a second on CPUs already busy: the
run fell to 3.00 M, each drive to about 250 thousand reads a second
while it was on, and the four drives at 138 us left that state in its
first window and stayed out (the first drive seen to leave it).  With
it on, every drive was at one interrupt a read and a read's age about
50 us; an interrupt's handler was about 2 us at the median, and it
found a kworker running in 80% of cases (18% a kworker in the NET_RX
softirq).  The trace changes what it measures, so t2-r1430 ran without
it (the tracer stopped before it attached, 3.54 M) and r1431 was not
run as a traced run (Mike: "stop the trace runs").

## Interrupt coalescing: the batch state on every drive

Mike, 22 November: "imposing backpressure could be a way to induce
'batch mode' on each NVMe ... implement that cheaply with an A/B".  The
cheapest is the drives' own interrupt coalescing, NVMe feature 0x08
(changeable, not saveable): `iops-coal.sh` A/B, A at 0 as at rest, B at
`0x0105` (an interrupt at 6 completions or 100 us), set on all eight
data drives before a B run and back to 0 after it.  Then
`iops-coal-sweep.sh` at a threshold of 3, 4 and 6 (`0x0102`, `0x0103`,
`0x0105`), each at 100 us, twice in turns.  nvme-cli 2.16 sends 0 for
`-v`, so the first A/B stopped after t2-r1431 (its read-back refused
the B) and ran again from r1432 with `--value`.  The drives in their
usual order, B350 and FDC9, per-second diskstats and interrupts:

| run | feature 0x08 | IOPS | each drive, k reads/s | read | interrupts a read |
|---|---|---|---|---|---|
| t2-r1431 | 0 | 3.17 M | 353 to 427 | 55 to 56 us | 1.00 |
| t2-r1432 | 0 | 3.13 M | 351 to 447 | 55 to 56 us | 1.00 |
| t2-r1433 | 6 / 100 us | 3.43 M | 317 to 531 | 106 to 128 us | 0.18 to 0.23 |
| t2-r1434 | 0 | 3.14 M | 362 to 432 | 55 to 56 us | 1.00 |
| t2-r1435 | 6 / 100 us | **3.70 M** | 354 to 568 | 107 to 122 us | 0.18 to 0.21 |
| t2-r1436 | 0 | 3.15 M | 346 to 439 | 55 to 56 us | 1.00 |
| t2-r1437 | 6 / 100 us | 3.46 M | 392 to 506 | 110 to 123 us | 0.18 to 0.20 |
| t2-r1438 | 3 / 100 us | 3.49 M | 412 to 512 | 79 to 84 us | 0.33 to 0.34 |
| t2-r1439 | 4 / 100 us | 3.45 M | 358 to 479 | 90 to 106 us | 0.26 to 0.27 |
| t2-r1440 | 6 / 100 us | 3.48 M | 394 to 498 | 108 to 120 us | 0.18 to 0.20 |
| t2-r1441 | 3 / 100 us | 3.49 M | 385 to 505 | 78 to 87 us | 0.33 to 0.34 |
| t2-r1442 | 4 / 100 us | 3.44 M | 339 to 494 | 89 to 99 us | 0.25 to 0.27 |
| t2-r1443 | 6 / 100 us | 3.43 M | 342 to 512 | 109 to 130 us | 0.19 to 0.22 |

- **Coalescing holds every drive in the batch state, nvme3 and nvme7
  included, from the first second to the last:** a coalesced drive's
  latency is flat second by second, and no drive went back.  At 0 no
  drive entered it in any of the four A runs, where in the runs before
  the trace two to five did; why is not known (nothing was attached:
  no BPF program but systemd's, no tracepoint, no kprobe, tracer nop).
- **The rate:** A 3.13 to 3.17 M (3.15 on average, four runs); a
  threshold of 6, 3.43 to 3.70 (3.50, five runs); 3, 3.49 both times;
  4, 3.44 and 3.45.  Coalescing at any of the three is 9 to 17% above
  A; between the three, the difference is within the spread from run
  to run.
- **The interrupts are the threshold:** one for 3 reads at 3, 4 at 4;
  at 6 about 5.3, the 100 us timer ending some batches first.  The
  latency a read is the threshold's: 78 to 87 us at 3, 89 to 106 at 4,
  106 to 130 at 6, against 138 in the state reached by itself.  So at
  3 the drives give the same rate with 30 us less a read.
- **It is not the natural state's whole gain.**  The fastest runs of
  the round (3.64 to 3.81 M) had their batching mounts' drives at 430
  to 500 thousand reads a second; coalesced, the drives are 317 to 568
  thousand, and the slowest of a run is often a port b drive (nvme7 in
  r1433, the port at 1.62 to 1.81 M either way).

Nothing in the kernel changed, and coalescing is back at 0 after every
run (the audit after each script reads the settled setting).  A
setting kept from this would be in `settled.sh` (or `settled-iops.sh`),
and needs Mike's word and the WRITE and READ passes first.

## Threshold 3 in settled-iops.sh, and the passes

Mike, 22 November: "yes, add threshold 3 to settled-iops.sh and run the
passes".  `settled.sh` has the coalescing as an item of its own since
`50cddb0cd668c` (each data drive's feature 0x08, 0 at rest, apply sets
and the audit reads back `EXP_NVME_COAL`), and `settled-iops.sh` holds
it at `0x0102` since `d045e3d967cae`, put back to 0 after its run.
`passes-coal.sh` ran the passes at 0, and again with the drives at
`0x0102` (Mike: "would be interesting to see what impact threshold of 3
has on the passes too"), then an IOPS run through `settled-iops.sh`:

| run | pass | coalescing | result |
|---|---|---|---|
| t2-r1444 | WRITE | 0 | **PASS, 77.88 GB/s**, no drive stepped down, no new warnings |
| t2-r1445 | READ | 0 | **PASS, 82.40 GB/s**, no new warnings |
| t2-r1446 | WRITE | 0x0102 | 76.77 GB/s (below 77.6), no drive stepped down, no new warnings |
| t2-r1447 | READ | 0x0102 | 80.99 GB/s, no new warnings |
| t2-r1448 | IOPS, `settled-iops.sh` | 0x0102 | **3.52 M IOPS** (ports 1.83 / 1.69), 13.45 us of server CPU a READ |

- **The settled setting passes:** at rest the drives stay at 0, as they
  have run, and the passes are the round's (77.88 and 82.40 GB/s; the
  READ pass against round 104's frame, drives 104.58 GB/s with local
  fio and the ports 98.31 with iperf3).
- **Threshold 3 always costs the passes:** 1.1 GB/s of WRITE (76.77,
  below the mark; not run again: Mike, "no re-run needed with threshold
  of 3, it was just an experiment to see if we could get away with
  always using threshold of 3") and 1.4 GB/s of READ (80.99).  So it is
  held for IOPS only, in `settled-iops.sh`, and not in `settled.sh`.
- **`settled-iops.sh` applies it:** the run's audit had every drive at
  0x0102 and the audit after its run every drive back at 0, and it read
  3.52 M, within the coalesced runs' 3.43 to 3.70.

## At settled-iops.sh with coalescing: where the rest is lost

`iops-coal-prof.sh` (Mike, 22 November: "run 3 IOPS runs with
settled-iops.sh, then run 3 with profiling to see why we cannot
consistently get 3.8M IOPS"), each drive's diskstats and interrupts a
second beside every run, B350 and FDC9:

| run | kind | IOPS | ports a / b | server CPU a READ | replies a pass |
|---|---|---|---|---|---|
| t2-r1449 | plain | 3.36 M | 1.79 / 1.57 | 13.71 us | 2.74 |
| t2-r1450 | plain | 3.37 M | 1.73 / 1.64 | 13.67 us | 2.77 |
| t2-r1451 | plain | 3.39 M | 1.78 / 1.61 | 13.59 us | 2.81 |
| t2-r1452 | profiled | 3.48 M | 1.76 / 1.72 | 13.61 us | 2.69 |
| t2-r1453 | profiled | 3.44 M | 1.76 / 1.68 | 13.58 us | 2.72 |
| t2-r1454 | profiled | 3.41 M | 1.88 / 1.54 | 13.70 us | 2.68 |

Every drive was at one interrupt for three reads in every run, at 76 to
96 us a read; nfsd's IPC 1.213 to 1.221 and LLC read misses 124 to 128
a READ in the three profiles.  What varies is how many reads a drive
is handed: nvme7 in t2-r1450 did 308 thousand a second at 89 us with
25.6 in flight, while nvme4 held 45 and did 549.

- **The client keeps up with the slow mount.**  nvme7's mount
  (192.168.0.234) in r1449 to r1451: 12.8 GB received a run against
  15.7 to 22.9 for the others, its client receive queues the smallest
  (37 to 46 KB, others up to 419), RTT 0.12 ms and retransmits like the
  others'.  On the server its sockets held the most unread requests
  (57 to 72 KB against 25 to 65): its READs wait for the server to read
  them.
- **The server's placement is uneven and stays so.**  The 96
  connections on nfsd's 48 CPUs (rtc_stats' conn lines at the load's
  fourth to sixteenth seconds, the same at each; `rebalanced` did not
  move):

| run | CPUs holding 1 / 2 / 3 / 4 / 5 connections |
|---|---|
| t2-r1452 | 13 / 26 / 6 / 2 / 1 |
| t2-r1453 | 10 / 29 / 8 / 1 / 0 |
| t2-r1454 | 18 / 16 / 10 / 4 / 0 |

- **A drive's rate follows its mount's crowding:** over the 24 mounts
  of the three profiled runs, a drive's reads a second against its
  mount's mean connections a CPU correlate at -0.83, about 146 thousand
  reads a second less for each connection a CPU more.  The three least
  crowded mounts (1.91 to 1.92) did 483 to 506 thousand, the two most
  (2.92, nvme7 in r1454; 3.17, nvme1 in r1452, three of its connections
  on CPUs holding four and five) 331 to 333.  Each mount:

    run       mount          drive    conns a CPU  k reads/s
    t2-r1453 192.168.1.231  nvme0n1  1.91        483
    t2-r1452 192.168.1.231  nvme0n1  1.92        506
    t2-r1453 192.168.1.233  nvme2n1  1.92        502
    t2-r1452 192.168.0.232  nvme5n1  2.17        466
    t2-r1454 192.168.1.231  nvme0n1  2.18        446
    t2-r1453 192.168.0.233  nvme6n1  2.20        441
    t2-r1454 192.168.1.232  nvme1n1  2.22        469
    t2-r1452 192.168.0.233  nvme6n1  2.25        426
    t2-r1452 192.168.1.233  nvme2n1  2.25        491
    t2-r1452 192.168.0.231  nvme4n1  2.30        420
    t2-r1452 192.168.1.234  nvme3n1  2.33        457
    t2-r1453 192.168.0.232  nvme5n1  2.33        442
    t2-r1454 192.168.0.232  nvme5n1  2.33        462
    t2-r1452 192.168.0.234  nvme7n1  2.36        431
    t2-r1453 192.168.0.231  nvme4n1  2.36        394
    t2-r1453 192.168.0.234  nvme7n1  2.36        429
    t2-r1454 192.168.1.234  nvme3n1  2.36        501
    t2-r1453 192.168.1.232  nvme1n1  2.42        394
    t2-r1454 192.168.1.233  nvme2n1  2.42        492
    t2-r1453 192.168.1.234  nvme3n1  2.50        414
    t2-r1454 192.168.0.231  nvme4n1  2.60        382
    t2-r1454 192.168.0.233  nvme6n1  2.60        387
    t2-r1454 192.168.0.234  nvme7n1  2.92        333
    t2-r1452 192.168.1.232  nvme1n1  3.17        331

  At 2.0 a CPU the fit gives about 490 thousand a drive, 3.9 M in all.
- **Why the rebalancer does not fix it:** `svc_rtc_rebalance()` (every
  250 ms in settled-iops.sh) compares CPUs by busy, and every CPU with
  two or more connections reads 96 to 100%: it cannot tell five from
  two.  Its gate needs the busiest less the least busy to exceed the
  busiest's share (its busy over its connections) plus 10: 100 - 72 =
  28 is not more than 100 / 5 + 10 = 30, so CPU 26's five stay.  The
  CPUs with one connection were 72 to 88% busy.  The placement itself
  (`svc_rtc_place()`, the least loaded at a connection's first
  receive) races as the 96 connect together.

Next (proposed): rebalance by connections when the busy saturates (of
the CPUs at the highest busy, the one with the most connections; move
when it holds two more than the least loaded), to two a CPU.

## Rebalancing by count: the A/B, the passes, the new defaults

`8d133a8f23603` "SUNRPC: Rebalance rtc connections by count when busy
cannot tell" adds `svc_rtc_rebalance_count`: each rebalance pass first
moves one connection from the eligible CPU holding the most to the one
holding the fewest when they differ by two or more.  Built into
`$L/sunrpc-177-rbcount` (sunrpc F1BC30107C68CFF14BCCBAF, every export
the same, nfsd FDC9 loaded as it is) and in `updates/`.
`iops-rbcount.sh` at settled-iops.sh (coalescing at 3, the rebalancer
every 250 ms):

| run | count | IOPS | ports a / b | p99 ms | CPUs holding 1 / 2 / 3 / 4 / 5, load s16 |
|---|---|---|---|---|---|
| t2-r1455 | N | 3.44 M | 1.83 / 1.61 | 3.36 / 3.82 | 12 / 26 / 8 / 2 / 0 |
| t2-r1456 | Y | **3.64 M** | 1.81 / 1.82 | 2.97 / 3.06 | 0 / 48 / 0 / 0 / 0 |
| t2-r1457 | N | 3.49 M | 1.75 / 1.74 | 3.69 / 3.56 | 14 / 23 / 8 / 3 / 0 |
| t2-r1458 | Y | **3.66 M** | 1.81 / 1.84 | 2.97 / 2.93 | 0 / 48 / 0 / 0 / 0 |
| t2-r1459 | N | 3.46 M | 1.84 / 1.63 | 3.85 / 4.49 | 16 / 21 / 7 / 3 / 1 |
| t2-r1460 | Y | **3.68 M** | 1.84 / 1.84 | 2.97 / 2.83 | 0 / 48 / 0 / 0 / 0 |

With it every CPU held two connections by the load's fourth second
(50 to 61 moves after the clients connect) and every drive read 450 to
477 thousand a second; 3.66 M on average against 3.46, the two sets
apart, the ports even and the p99 lower.

The passes (`iops-rbcount.sh`, then `passes-rbcount.sh` with the
rebalancer at 250 ms and the count on, so that both run in them):

| run | pass | rebalancer / count | result |
|---|---|---|---|
| t2-r1461 | WRITE | 0 / N | PASS, 77.87 GB/s, no drive stepped down, no new warnings |
| t2-r1462 | READ | 0 / N | PASS, 82.56 GB/s, no new warnings |
| t2-r1463 | WRITE | 250 ms / Y | PASS, 77.72 GB/s, no drive stepped down, no new warnings |
| t2-r1464 | READ | 250 ms / Y | PASS, 82.72 GB/s, no new warnings |

So `settled.sh` holds both for every mode since `e9c355385f49e` (Mike:
"having the rebalancer on (250ms) and rebalance_count Y is suitable
for settled.sh, so for all test modes it would default to one: WRITE,
READ and IOPS"), and `settled-iops.sh` no longer sets the rebalancer
itself (`fa56889c74972`).  A sunrpc without `8d133a8f23603` now audits
BAD.

At the new defaults (`iops-rbdefault.sh`): t2-r1465 3.64 M, r1466
3.65, r1467 3.64, and the profile run r1468 3.63 (all at two
connections a CPU, 2.73 to 2.88 replies a pass, p99 2.83 to 3.10 ms).
The spread from run to run is 0.02 M.

## What is left to 3.8 M

The server's CPU a READ.  Against t2-r1376 (3.77 M, round 175's
profile on sunrpc AAC8, coalescing 0, its drives in the batch state by
themselves): 13.88 us a READ (nfsd CPUs 11.44, rings 2.44) against
r1468's 14.52 (12.00, 2.52); replies a pass the same (2.91, 2.88).
Matched stage for stage (r1468's profile has no xeu symbols, so the
NIC driver and TX completion stages of r1376's are in other frames
there, and the rings cannot be compared):

| stage | t2-r1376 | t2-r1468 |
|---|---|---|
| TX of the reply (tcp_sendmsg) | 1.25 us | 1.50 (qdisc and device queue 0.17 to 0.35) |
| RFS/RPS hand-off, IPI | 0.18 | 0.43 |
| RX on the nfsd CPU (process_backlog) | 1.76 | 1.92 |
| skb and page free | 0.92 | 1.03 |
| nfsd READ and XDR, with XFS | 2.40 | 2.37 |
| sunrpc (rtc, dispatch) | 1.64 | 1.60 |
| block, NVMe, iomap | 0.91 | 0.96 |

Candidates: the coalescing threshold again now that the placement is
even (3, 6, 0); the server's qdisc, whose cost a READ doubled; and the
profile's missing xeu symbols, before the rings are compared.

## Coalescing at 3 and 6, with the placement even

After tardis2's power reset of 22 November (both ports up), the first
candidate above (Mike, 22 November: "do the counters-reverted A/B
with profile runs, but after trying coalescing at 3 and 6 (A/B, twice
each)"): `iops-coal36.sh`, plain runs through 174's `iops.sh` at the
new defaults, on sunrpc F1BC and nfsd FDC9.  Every drive read the
value it ran at during the load (`conn/coal.txt`) and 0 after; every
run had 48 CPUs holding 2 connections each, no new kernel warning.
Reads an interrupt are the drives' completions over their interrupts,
seconds 4 to 20 of the samplers.

| run | coalescing | IOPS | server us a READ | client us a READ | replies a pass | reads an interrupt |
|---|---|---|---|---|---|---|
| t2-r1469 | 3 (`0x0102`) | 3.62 M | 13.61 | 10.61 | 2.96 | 2.99 |
| t2-r1470 | 6 (`0x0105`) | 3.65 M | 13.50 | 10.26 | 4.99 | 5.56 |
| t2-r1471 | 3 | 3.61 M | 13.83 | 10.50 | 2.83 | 2.99 |
| t2-r1472 | 6 | 3.55 M | 13.88 | 10.41 | 5.22 | 5.49 |

6 takes half the drives' interrupts and batches replies near 5 a pass
against 3, and buys nothing: 3.60 M at 6 against 3.615 at 3, the
server's CPU a READ the same within the runs' spread.  The interrupts
saved are not where the server's time goes.  `settled-iops.sh` stays
at 3.  (Each run's own closing audit printed "8 item(s) BAD": `iops.sh`
audited the host at rest with the run's `EXP_NVME_COAL` still set,
fixed in `ea315e3d1f0e4`; `settled-iops.sh`'s apply after each run and
the script's last audit both read the settled setting.)

## The rtc drain counters: an A/B with profile runs

The question after r1468 (Mike, 22 November: "do the counters-reverted
A/B with profile runs"): AE79 with the drain counters (B350) took
nfsd's CPU a READ from AAC8's 11.37-11.85 us to 12.25-12.46; does the
rest of it, after the count rebalance (F1BC, 12.00 at r1468), come
from the counters?  B is sunrpc **0EA5** (`0EA5E56FC6D26DEC36B1200`),
the tip with `bf7f6b82e238d` "SUNRPC: Count the rtc drain passes per
connection" and `8be1170c5b9cd` "SUNRPC: Count the rtc drain passes by
replies sent" reverted (in that order: the handoff's order, the older
first, conflicts), only `net/sunrpc/svc_xprt.c`, its exports the same
as F1BC's, built in the main checkout into
`/var/tmp/zc-run-logs/sunrpc-177-nocounters` and the tree put back at
the tip.  `profile-counters.sh`: t2-r1473 to r1476 through round 175's
`profile-place.sh` (`RTC_SNAP=1`), F1BC and 0EA5 in turns, each swap a
`step.sh` step with nfsd FDC9, then `settled.sh apply`; F1BC is back
in `updates/` at the end, the audit at the settled setting.  Every
run placed 96 connections on 48 CPUs, 2 each.  t2-r1474's 2 new
warnings are the E1 mailbox's `XSL_MSG_EU_TX_RING_STATS_GET` timing
out (110) on port b, as in "Management mailbox timeouts with the ports
up" in `PORT-DEAD-AFTER-BOOT.md`; both ports pinged 3 of 3 after it.

| run | sunrpc | IOPS (ports) | nfsd us a READ (profile) | rings | server us (mpstat) | nfsd IPC | nfsd LLC read misses a READ | replies a pass |
|---|---|---|---|---|---|---|---|---|
| t2-r1473 | F1BC | 3.54 M (1.87 / 1.68) | 12.19 | 2.58 | 13.74 | 1.200 | 125 | 2.87 |
| t2-r1474 | 0EA5 | 3.60 M (1.81 / 1.79) | 12.18 | 2.56 | 13.87 | 1.199 | 123 | 2.93 |
| t2-r1475 | F1BC | 3.67 M (1.85 / 1.83) | 11.86 | 2.49 | 13.43 | 1.228 | 124 | 2.81 |
| t2-r1476 | 0EA5 | 3.65 M (1.87 / 1.78) | 11.77 | 2.47 | 13.15 | 1.241 | 119 | 2.93 |

**The counters cost nothing.**  Each pair is level (12.19 against
12.18, 11.86 against 11.77), and the spread is between the pairs, not
the sides: both sides fell 0.33-0.41 us from the first pair to the
second, with IPC up and L2 refills down (359-375 a READ to 333-339) on
both.  F1BC averages 12.03 us and 3.61 M, 0EA5 11.98 and 3.63 M.
Against the handoff's table: all four runs read below B350's
12.25-12.46, and r1475 and r1476 are at the top of AAC8's range
(11.37-11.85) and its IOPS (3.64-3.77 M).

| sunrpc | runs | nfsd us a READ | IOPS |
|---|---|---|---|
| AAC8 (no counters, before AE79) | r1376-1381, r1400-1402 | 11.37-11.85 | 3.64-3.77 M |
| B350 (AE79 + counters), placement uneven | r1452-1454 | 12.25-12.46 | 3.41-3.48 M |
| F1BC (B350 + count rebalance), placement even | r1468, r1473, r1475 | 11.86-12.19 | 3.54-3.67 M |
| 0EA5 (F1BC less the counters) | r1474, r1476 | 11.77-12.18 | 3.60-3.65 M |

So the counters are cleared, and what is left between F1BC and AAC8,
if anything beyond this boot's spread, is what AE79 changed against
AAC8.  Against what the machine does without NFS (round 108's local
fio: the drives read 18.78 M IOPS), NFS reads 3.54-3.67 M, a fifth,
with the server 75-78% busy and its nfsd CPUs the limit as before.

## What AE79 changed against AAC8, and what it costs

AE79 is AAC8 with two code commits, both in `net/sunrpc/svc_xprt.c`
(round 175's README, "the parked-count fix"):

- `680f709896fa2` "SUNRPC: Sum the rtc pool's parked count near the
  service ceiling": in `svc_rtc_fast()`, on every call, the ceiling
  check moves from `percpu_counter_read()` to
  `__percpu_counter_compare()` at batch `SVC_RTC_PARKED_BATCH` (64).
  That reads the shared count as before and sums every CPU's count,
  under the counter's raw spinlock with interrupts off, only while
  the count is within 64 x 64 CPUs = 4096 of the ceiling.  The ceiling
  is `SVC_RTC_CONN_PARKED` (32) a thread: 24576 at settled-iops.sh's
  768 threads, 16384 at the settled 512.  The exact sum would need
  20480 (or 12288) calls parked; the pool that parks them peaks at 768
  rqsts (`pool_peak` in every run since r1468), and the client has at
  most 4608 READs outstanding.  So only the rough read runs: in the
  profiles `__percpu_counter_compare` takes 0.065 to 0.081% of the nfsd
  CPUs' samples (t2-r1468, r1473, r1476), about 0.01 us a READ, and
  `percpu_counter_sum` none.
- `8f01273f6cefd` "SUNRPC: Raise the rtc pool's high water from the
  growth's exact count": in `svc_rtc_pool_fill()`, a work item under
  `svc_rtc_mutex` that runs only when a pool grows; one compare and
  store beside the exact sum it already took.  Nothing a READ runs.

What came after AE79 on the tip is no more: `e42662bb92768` counts
the pools' size only when a pool is resized or freed, `5e8022d8a3f4d`
is the KUnit suite's, the drain counters cost nothing (above), and the
count rebalance only moves connections.

So the code does not explain the gap.  AAC8's 11.37 to 11.85 came on
the boot before the crash of 22 November, early (t2-r1376 to r1387),
and AAC8 itself ran 3.37 M on the boot after it (t2-r1397, "AAC8 does
not hold on this boot").  On this boot F1BC and 0EA5 read 11.77 to
12.19 and both sides moved together.  What is left between them is
the spread from run to run and from boot to boot.  The profiles of
t2-r1376 to r1381 went with `/dev/shm` in that crash, so their stacks
cannot be set beside these.

## AAC8 against F1BC on one boot: stopped before its first run

`profile-aac8-f1bc.sh` (23 November, 00:27) swapped AAC8 in, and
`settled.sh apply` ended in "FAILED, 1 item(s) BAD":
`svc_rtc_rebalance_count` is not in AAC8, which comes before
`8d133a8f23603`, and the settled setting wants it at Y.  The script
checked only the srcversion and went on, the run's own apply refused,
and profile.sh waited on a load that never started.  Stopped at 00:31
(by its PIDs), no client mounted and nothing on the wire; F1BC and
FDC9 put back in `updates/` and loaded through `step.sh`, the audit
at the settled setting, both ports 3 of 3.  The run's directory, its
`apply.txt` only, is kept as `t2-r1477.stopped`.  `settled.sh` has
the switch to hold a run off it, `EXP_RTC_REBALANCE_COUNT=N` (a
sunrpc without the parameter is not BAD while N is wanted); with it
the A/B is no longer like for like, which is Mike's to decide.

## AAC8 at count N against F1BC at Y, on one boot

Run again with each sunrpc as it was settled (Mike, 23 November: "AAC8
at N, F1BC at Y"): AAC8's swap and runs held at
`EXP_RTC_REBALANCE_COUNT=N`, F1BC's at Y, t2-r1478 to r1481 through
`profile-place.sh` (`profile-aac8-f1bc.sh`, `140deb15c2670`).  Every
swap audited clean at its hold; no new kernel warning; F1BC and FDC9
back in `updates/` at the end, the settled setting, both ports 3 of 3.

| run | sunrpc | IOPS (ports) | p99 ms (a / b) | nfsd us a READ | rings | nfsd IPC | LLC read misses a READ | placed (CPUs with 1/2/3/4/5) |
|---|---|---|---|---|---|---|---|---|
| t2-r1478 | AAC8, N | 3.49 M (1.80 / 1.69) | 3.92 / 4.42 | 12.25 | 2.62 | 1.229 | 121 | 12 / 29 / 3 / 3 / 1 |
| t2-r1479 | F1BC, Y | 3.63 M (1.81 / 1.82) | 2.93 / 2.97 | 12.04 | 2.53 | 1.216 | 126 | 0 / 48 |
| t2-r1480 | AAC8, N | 3.44 M (1.81 / 1.62) | 3.59 / 3.78 | 12.33 | 2.64 | 1.229 | 124 | 14 / 22 / 10 / 2 |
| t2-r1481 | F1BC, Y | 3.67 M (1.85 / 1.82) | 2.97 / 3.06 | 11.83 | 2.49 | 1.229 | 123 | 0 / 48 |

**On this boot F1BC is the faster, in both pairs:** 3.63 and 3.67 M
against 3.49 and 3.44, 11.83 to 12.04 us of nfsd CPU a READ against
12.25 to 12.33, and a p99 under 3.1 ms against up to 4.4.  The cache
counters are the same on both (IPC 1.216 to 1.229, 121 to 126 LLC read
misses a READ), so what differs is not the cost of the code but where
the connections sit: AAC8 leaves 1 to 5 a CPU, and the port whose
mounts land on the crowded CPUs falls behind (port b, 1.62 to 1.69 M),
as round 177's rebalance A/B found at N (t2-r1455 to r1460).
AAC8's 11.37 to 11.85 us and 3.64 to 3.77 M came on the boot before
the crash, where its placement happened to fall well; they were that
boot's, not AAC8's.  Nothing on the tip since AAC8 costs a READ, and
the count rebalance is worth about 0.2 M IOPS against AAC8 here.  The
first try at this A/B is "stopped before its first run" above.

## t2-r1482: a profile at settled-iops.sh, to pick the next round

Mike, 23 November: "please do a profile run of IOPS with the
settled-iops settings ... so that we can pick the next round".  One run
through `profile-place.sh` (`RTC_SNAP=1`) on F1BC and FDC9: **3.63 M
IOPS** (ports 1.82 / 1.81), p99 3.03 / 3.00 ms, server 77% busy, 48
CPUs at 2 connections, no new kernel warning.  14.67 us of busy CPU a
READ: nfsd's CPUs 12.14, the rings 2.53; IPC 1.216, 127 LLC read
misses a READ.

| stage | us a READ | share |
|---|---|---|
| nfsd READ and XDR | 2.39 | 16.3% |
| TCP/IP receive | 2.22 | 15.2% |
| TCP/IP send | 1.90 | 13.0% |
| sunrpc (rtc, dispatch) | 1.58 | 10.8% |
| RPC receive (socket) | 1.37 | 9.3% |
| softirq (other) | 1.28 | 8.7% |
| skb and page free | 1.05 | 7.1% |
| block, NVMe, iomap | 0.97 | 6.6% |
| auth and creds | 0.67 | 4.5% |
| fh_verify, export, DRC | 0.52 | 3.5% |

The network is 7.60 us of it.  Against t2-r1376 (AAC8's fast profile,
"What is left to 3.8 M"): the RFS/RPS hand-off 0.44 us against 0.18,
RX on the nfsd CPU 2.02 against 1.76, the reply's TX 1.52 against
1.25.  In the TX, `__dev_xmit_skb` is 0.62 us a READ, 0.26 of it the
driver (`dev_hard_start_xmit`) and the rest fq_codel under mq, its
lock 0.14.

The leaves of the modules are partly misnamed: nfsd's read completion
shows `do_trace_event_raw_event_nfsd_seq4_status` and
`trace_trigger_soft_disabled` frames (0.27 us a READ) with no event
enabled (`set_event` empty), and `nla_ok` calling
`percpu_counter_add_batch`; xeu has no symbols.  The stages, which
are by path, hold; a target inside nfsd or xeu needs the modules'
symbols first.

### t2-r1482's leaves named from kallsyms

The record holds no build-ids (`perf record -N`), and perf, matching
modules without them, gave xeu raw addresses and misnamed part of
nfsd, sunrpc and xfs.  `fb8c026a0ff11` makes `profile.sh`,
`profile-net.sh` and `flame.sh` resolve with `--kallsyms=/proc/kallsyms`
(right while no module is reloaded between record and script; none
was after t2-r1482's).  Its stages, leaves, network stages and flame
graphs are redone from the same `perf.data`; the first ones are kept
in `t2-r1482/nokallsyms/`.  What moved (us a READ):

| stage | misnamed | from kallsyms |
|---|---|---|
| nfsd READ and XDR | 2.39 | 1.58 |
| XFS | (in the line above) | 0.82 |
| NIC driver (xeu) | (in TCP) | 1.07 (rings 0.83) |
| TCP/IP receive | 2.22 | 1.46 |
| TCP/IP send | 1.90 | 1.69 |
| sunrpc (rtc, dispatch) | 1.58 | 1.63 |
| auth and creds | 0.67 | 0.57 |
| fh_verify, export, DRC | 0.52 | 0.55 |

Rounds before this one name module leaves the same wrong way where
their records were taken with `-N`; their stages by path are as good
as the attribution of the misnamed frames.

The named leaves on nfsd's CPUs:
- XFS's locks, 0.40: `down_read_trylock` 0.22 (IOLOCK in
  `xfs_file_dio_read` 0.11, ILOCK in `xfs_read_iomap_begin` 0.10) and
  `__up_read` 0.19; round 175 measured them and kept only the
  `ili_lock` change, both others judged large.
- `percpu_counter_add_batch`, 0.26: about six adds a READ, about 35 ns
  each: nfsd's read stats in `nfsd_finish_read` 0.09, the pool's
  `sp_messages_arrived` in `svc_xprt_recv_call` 0.07, the reply
  cache's stats in `nfsd_cache_lookup` 0.03, the parked count in
  `svc_rtc_after_process` 0.03.
- `ktime_get` at four places, about 0.18 (blk-mq's start and
  accounting, `svc_xprt_recv_call`, TCP's receive).
- `nfsd_fh_borrow` 0.18 and `nfsd_exp_borrow` 0.12 self.

On the rings' CPUs (2.53 us): `xeu_tx_poll` 0.82 with `tcp_wfree`
0.18 (the reply's skb freed away from the CPU that sent it), and
`xeu_rx_poll` 0.78 with the RFS hand-off (`enqueue_to_backlog`,
`__smp_call_single_queue`, the IPI) 0.23 of it.

### The sunrpc (rtc, dispatch) stage of t2-r1482, taken apart

Mike, 23 November: "do 2, profile the sunrpc rtc stage".  From
t2-r1482's stacks named from kallsyms, each sample staged as
`stages.awk` stages it (the first frame from the leaf up that a rule
names): 1.63 us a READ have a `svc_` frame nearest the leaf.  No one
function holds much of it; grouped by what the code does:

| group | us a READ | where |
|---|---|---|
| the reply page's turnover | 0.34 | `svc_alloc_arg` > `svc_fill_pages` 0.27 (`alloc_pages_bulk`, the per-CPU list's `list_del`); `svc_rqst_release_pages` > `__folio_batch_release` 0.07 |
| the rtc pool's rqst get and release | 0.33 | `svc_rtc_pool_get`'s `lwq_dequeue` and its spin lock 0.16, uncontended (one shard a CPU, and a rqst is released by `svc_rtc_send_batch` on the connection's own work CPU); `svc_rtc_rqst_release` 0.09 self, `svc_rtc_unpark` 0.05, `svc_rtc_count_proc` 0.03 |
| counters and the clock | 0.19 | `percpu_counter_add_batch` 0.12 (`sp_messages_arrived` 0.07, the parked count's +1 and -1 0.06); `ktime_get` for `rq_stime` 0.06 |
| dispatch and the transport's state | 0.36 | `svc_process_common` 0.13 self, `svc_process` 0.04, `svc_xprt_received` 0.06, `svc_xprt_enqueue` 0.04, `svc_data_ready` 0.04, `svc_xprt_release` 0.05 self |
| the rest of the rtc's passes | about 0.4 | `svc_rtc_fast` 0.03 self, `svc_rtc_pass` 0.07, `svc_rtc_after_process` 0.05, `svc_rtc_kick`, `svc_rtc_recv_step`, `svc_send`, each under 0.04 |

The reply page is the one group tied to something outside sunrpc: a 4
KiB READ's reply page leaves in its skb, which TCP frees on a ring CPU
at the ACK (`tcp_wfree` 0.18 there), and the next is allocated on the
nfsd CPU, so the pages cross CPUs every READ.  Round 104's
`skb_tx_defer_max` (free an acknowledged skb on the CPU that built it)
was tried only for 1 MiB reads, where it lost 3.4 GB/s by moving the
frees onto the sending CPUs; at IOPS those are nfsd's, already the
limit (12.14 us a READ against the rings' 2.53).
