# Round 176: where the server's LLC read misses come from

Mike, 22 November: "yes, run the LLC-miss profile first", chosen in
round 175 ("Choosing round 176").  Round 175's fast profiles counted
140 LLC read misses and 320 L2 refills a 4 KiB READ on nfsd's CPUs,
about 9 KB from memory for each READ, and 30% of nfsd's cycles stalled
on memory (`profile-place.sh`, `t2-r1376` to r1381).  This round finds
which code takes them, and from its loads which structures, before
any change.

## The run: `profile-llc.sh`

One `settled-iops.sh` run of `nfs4k.sh <n>:96`, as round 160's
`profile.sh`, on build 546 with sunrpc `AE79328B434B82A375A342A` and
nfsd `FDC929E3275B75DD934AAAC` in `updates/`.  From the load's eighth
second, 8 s of two `perf record -a -g`, one sampling every 20011th
`ll_cache_miss_rd` and one every 50021st `l2d_cache_refill`, with
`perf stat` counting both beside them.  A sample stands for its period
of events, so samples x period / READs is misses a READ, by round
160's stages, by leaf function and by caller, for nfsd's CPUs and the
rings' apart, and `perf annotate` of the five leaves that miss most.

tardis2 has no SPE (only `armv8_pmuv3_0` and `arm_cmn_0`), so a sample
names an instruction a few after the load that missed, not the data
address.  The structure is read from the annotated loads.

## `t2-r1395` (22 November, 04:10): spread thin

3.62 M IOPS (ports 1.80 / 1.82), no new kernel warning, a slow run
(below).  `perf stat` over the window: on nfsd's CPUs 695 LLC reads,
**148 LLC read misses** and 372 L2 refills a READ; on the rings' 38,
15 and 23.  Round 175's fast runs counted 140 and 320 on nfsd's CPUs,
so this run takes about 5% more misses and 16% more refills.  The
samples agree with the counts (137 and 343 a READ on nfsd's CPUs).

LLC read misses a READ by stage, nfsd's CPUs: RPC receive (socket)
26.3, nfsd READ and XDR 24.8, sunrpc 14.7, fh_verify, export and DRC
12.8, TCP/IP send 11.4, TCP/IP receive 9.5, skb and page free 9.0, XFS
7.1, auth and creds 6.8, block 5.0.  **No single leaf takes more than
3% of them**: `handle_softirqs` 4.1 (the samples land where interrupts
are enabled again, a PMU's skid, not a load of its own), `_raw_spin_lock`
3.1, the dentry's lockref (`lockref_get` 3.6, `lockref_put_return`
0.6), `percpu_counter_add_batch` 2.7, `napi_pp_put_page` 2.4,
`rx_loan_copies_count` 3.8 and `rx_loan_table_release` 2.0 (the
receive region's accounting), the inode's `i_rwsem` (`down_read_trylock`
1.9, `__up_read` 1.6), `xfs_iext_lookup_extent` 1.6.  The largest L2
refill leaf is `nfsd_fh_borrow`, 13.2 of 343.

Two limits on reading it: callers two frames up are unreliable on
arm64 for a leaf that saves no frame (some name a tracepoint's inline
helper), and the host has no vmlinux for build 546, so only module
functions can be annotated; for the kernel's own the samples' offsets
are in `$L/t2-r1395/`.  What it shows: the misses are the 48 files'
shared lines (dentry lockref, `i_rwsem`, spin locks) and the receive
path's own structures, many places a few misses each, not one cold
structure.  It is a slow-arm run, so the A/B below comes first.

## The A/B: is it the parked-count fix or the boot? (`ab-parked.sh`)

Mike: "it does concern me that the last IOPS runs weren't consistent
with what we had been seeing more recently with 3.75 to 3.80".  They
were not: round 175's six runs on sunrpc `AAC8…`, `t2-r1382` to r1387,
read 3.72 to 3.81 M (mean 3.76) at 12.77 to 13.08 µs of the server's
CPU a READ; the three on `AE79…`, `t2-r1390` to r1392, 3.44 to 3.64
(mean 3.54) at 13.19 to 14.14, with budget exhausted a third lower
(fewer replies a send pass), and `t2-r1395` 3.62.

Two things changed between them.  The path's code: `680f709896fa2` and
`8f01273f6cefd` in `svc_xprt.c`, 21 lines; everything else since is
KUnit tests.  The ceiling's exact sum cannot be what costs: the
ceiling is 32 x 768 threads, 24576, the sum runs only within 4096 of
it, and `t2-r1393` has no sample of `percpu_counter_sum()` or
`__percpu_counter_compare()` in 522k.  The high water from the exact
count can change how far the rtc pool grows, which rtc_stats does not
show.  And the boot: `svc_rtc_kunit` took tardis2 down twice, so the
slow runs are on the boot of 01:12, the fast ones on the boot before.

`ab-parked.sh`: six IOPS runs on this boot, `t2-r1396` to r1401, A
(`AAC8…`) and B (`AE79…`) in turns, each after its own swap of that
sunrpc with nfsd `FDC9…` and `settled.sh apply`, so both arms come
from a fresh load.  B is left in `updates/`.

**Stopped after one run (Mike, 22 November: "ok, stop runs now so I
can install debuginfo"):** `ab-parked.sh` was stopped at 04:20, before
its second swap, and `t2-r1396` (A, sunrpc `AAC8…`) ran to its end
and restored the settled setting: **3.70 M IOPS** (ports 1.82 / 1.88),
13.15 µs of the server's CPU a READ, replies a pass 3.12, budget
exhausted 948k, no new kernel warning.  That is the fast runs'
signature (replies a pass 2.93 to 3.20 in `t2-r1382` to r1387), on
this boot, so the boot alone does not make a run slow; one run cannot
say more.  AAC8 is left in `updates/` (AE79 is in
`/var/tmp/zc-run-logs/sunrpc-parked-fix/`).  To finish the A/B, run
`t2-r1397` to r1401 from B.  Mike installs kernel-debuginfo for build
546 next, for a `vmlinux` to annotate the kernel's own leaves.

**tardis2's root was full (22 November, 04:30):** 264 MB free of 60 GB,
and the debuginfo's dnf sat in `syncfs()` behind writeback.  Freed 5.2
GB without removing a record: every text record over 20 MB and an hour
old in `/var/tmp/zc-run-logs/` (49 files, the 4.4 GB of them mostly
the `napi.txt` of `t2-r423` to r431) compressed with `zstd --rm`, so
those paths now end in `.zst` (`zstdcat` to read).  Then
kernel-16k-debuginfo for build 546 installed, its `vmlinux` (build ID
`3f3d7e3b…`) the one `t2-r1395`'s samples name.

## The kernel's own leaves annotated (`t2-r1395`, with build 546's `vmlinux`)

`perf annotate --vmlinux` on nfsd's CPUs (8-55), each hot instruction
taken back to its load with `addr2line`.  The PMU's skid puts a sample
on the instruction after the one that missed, or at the first use of
the loaded value.  LLC read misses a READ, of 137 on nfsd's CPUs:

| leaf | misses a READ | the load that misses | the line, and why it is not in this CPU's caches |
|---|---|---|---|
| `lockref_get`, `lockref_put_return` | 3.6 + 0.8 | the `cas` on `d_lockref` (79% of `lockref_get`'s samples), `lib/lockref.c:44`; the put at `:100` | the dentry of the file read, a reference taken in `nfsd_set_fh_dentry()` and dropped in `fh_put()` on every READ: 48 files' dentries written from every nfsd CPU, so the line comes from another CPU's cache each time |
| `rx_loan_copies_count` | 3.8 | the four `this_cpu_add()`s, `net/core/rx_loan.c:397` to 401, about one miss each | per-CPU counters (host-wide and the consumer's own) of the receive region's copied bytes, counted once a received record; each is a line of its own that this CPU wrote last a READ before, and the READ's 9 KB pushed it out |
| `xfs_ilock_nowait`'s `down_read_trylock`, `__up_read` | 1.9 + 1.6 | `i_rwsem`'s count | as round 175: every nfsd CPU takes the files' IOLOCK and ILOCK shared |
| `napi_pp_put_page` | 2.4 | `compound_head()` of the page (`skbuff.c:1031`, 44%) and `pp_ref_count`'s `atomic_long_sub_return` (`page_pool/helpers.h:297`, 44%) | the received skb's page: its `struct page` written last on the ring CPU that filled it, freed on the nfsd CPU |
| `rx_loan_table_release`, `rx_loan_table_reset_consumer` | 2.0 + (in the reset) | `t->count` (`rx_loan.c:286`) and the table's checks at `:347` | the connection's receive table, whose own lines are cold by the time its next record is published |
| `_raw_spin_lock` | 3.1 | the lock word (94% at the `cbnz` after the `cas`) | most of it the qdisc's lock in `__dev_xmit_skb()` (1.3), shared by the connections sending on one transmit queue |
| `handle_softirqs` | 4.1 | none: 99% on the `rbit` after interrupts are enabled again | samples held while interrupts were off, not a miss of its own |

**What this round finds:** about 17 of the 137 misses a READ are in
those six places, and two kinds of line make them: lines that every
nfsd CPU writes (the files' dentries and `i_rwsem`, the qdisc's lock,
the ring CPU's pages), which no cache can keep, and lines a CPU wrote
itself a READ ago that were pushed out (the receive region's per-CPU
copy counters, the connection's receive table).  The other 120 are
spread over the receive path, nfsd's decode and dispatch, and XFS and
block, a fraction of a miss a function.  No single structure stands
out, and no change is made in this round.

**To come back to (Mike: "we may need to come back to addressing any
inefficiencies that are found"),** each a small change of its own,
largest first:

1. **The dentry reference a READ (4.4).**  The fh borrow already
   keeps the dentry; a READ through it need not take and drop its own
   reference on the shared `d_lockref` (the borrow's lifetime rules
   decide whether it can).
2. **The receive region's copy counters (3.8).**  Four per-CPU adds a
   record, on two lines, only to report copied bytes: one line, or a
   count kept in the connection and folded in at release.
3. **The XFS inode locks (3.5).**  Round 175's ILOCK and IOLOCK
   candidates, now also measured in misses.
4. **The connection's receive table at release and reset (about 2.5).**
   Its count and flags on one line read first, or prefetched when the
   record is published.
5. **The received page's free on the nfsd CPU (2.4)** and **the
   qdisc's lock (1.3)**: the ring and the transmit queue's sharing,
   which round 166's placement A/B already tried from another side.
