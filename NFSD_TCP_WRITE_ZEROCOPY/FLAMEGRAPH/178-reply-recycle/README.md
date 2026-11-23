# FLAMEGRAPH round 178: the reply page recycle for small replies

Mike, 23 November: "for page turnover.. why are we needing to allocate
and free, why not reuse?", then "yes, bring back the recycle for small
replies".

## Why the pages turn over

t2-r1482's sunrpc stage (round 177, "The sunrpc stage of t2-r1482,
taken apart") gave 0.34 us of nfsd's CPU a READ to the reply pages:
`svc_fill_pages()` 0.27 and the release 0.07.  nfsd reads direct
(`io_cache_read` 2), so the drive writes the data into one of the
rqst's own reply pages, and the reply's head is another; both are
spliced into TCP, which holds them until the client's ACK.  The rqst
drops its references at release, so each page's last reference goes
with the ACK, on a ring CPU, and the page goes to that CPU's free
lists, while the nfsd CPU's own lists run empty and refill from the
zone.  Two pages a READ make that one-way trip, about 7 M a second at
3.6 M IOPS.

## What was tried before, and why this is not that

Round 104 reused reply pages twice, both for 1 MiB reads: READ
confinement in the receive region (`svc_tcp_rx_region_reads` Y, 5 to
8.5 GB/s lost and the region's peak nearly tripled) and the recycle of
16 November (`6b942319dcace`, dropped in `fc55a28910833`: reads 62 to
65 GB/s against about 71, the NIC draining recycled pages more slowly;
the zero-copy send with fresh pages did not).  That recycle sent a
reply zero copy under a descriptor of its own whose completion, on the
ACKing CPU, gave the pages back, and took only replies of 64 KiB or
more: no 4 KiB READ ever reached it.  Since then the rtc send FIFO
sends a pass's replies in one `sock_sendmsg()` with
`MSG_SPLICE_PAGES` (`svc_tcp_sendto_batch()`), which a descriptor a
reply would break up.

The tip's `svc_reply_recycle` leaves the send as it is.
`svc_xprt_release()` keeps the rqst's references to its reply pages on
a FIFO of the releasing CPU's, and `svc_fill_pages()` takes pages from
the head of its CPU's FIFO once each is back to the FIFO's one
reference, before it calls the page allocator; the ACK's put is then a
decrement on the ring CPU, not a free.  Plain order-0 pages only (no
mapping, not on the LRU, not charged, not page_pool's); a FIFO at its
limit lets its oldest go.  `svc_reply_recycle_stats`: kept, reused,
evicted (let go at the limit), busy (fills that found the head still
held), held.

## The A/B

sunrpc 4F73 (`4F73FD2A0618BECBEA25630`, `$L/sunrpc-178-recycle`, built
from the tip with `build-sunrpc.sh`: F1BC with the recycle, its exports
the same) beside nfsd FDC9.  [ab-recycle.sh](ab-recycle.sh): t2-r1483
at 0, r1484 at 1024, r1485 at 0, r1486 at 1024, each through round
175's `profile-place.sh` at settled-iops; then the WRITE pass (r1487)
and the READ pass (r1488) at 1024, the READ pass because the 1 MiB
reads are where reuse lost before.  1024 pages a CPU: each nfsd CPU
turns over about 150 k pages a second; at most 48 x 1024 x 16 KiB =
768 MiB held.

## The results (23 November)

[ab-recycle.sh](ab-recycle.sh), `/var/tmp/zc-run-logs/ab-recycle-178.log`:

| run | recycle | M IOPS | ports a / b | server us a READ | client us | mean / p99 ms (a) |
|---|---|---|---|---|---|---|
| t2-r1483 | 0 | 3.62 | 1.84 / 1.78 | 13.44 | 10.61 | 1.45 / 3.16 |
| t2-r1484 | 1024 | **3.77** | 1.89 / 1.88 | **13.07** | 10.44 | 1.41 / 2.90 |
| t2-r1485 | 0 | 3.67 | 1.83 / 1.83 | 13.43 | 10.46 | 1.46 / 2.93 |
| t2-r1486 | 1024 | **3.78** | 1.90 / 1.88 | **13.04** | 10.41 | 1.40 / 2.83 |
| t2-r1487 | 1024 | WRITE pass **PASS, 77.92 GB/s**, no drive stepped down, no new warnings | | | | |
| t2-r1488 | 1024 | READ pass **PASS, 82.33 GB/s** (41.09 / 41.24, the wire 41.34 / 41.38), no new warnings | | | | |

No new kernel warning in any run.

- **Both runs with the recycle read above every run without it on this
  boot** (r1469 to r1472 and r1483, r1485: 3.55 to 3.67 M), at 0.37 to
  0.39 us less of the server's CPU a READ, both ports even.
- **The stages (`stages.txt`), us a READ, all CPUs 14.40 and 14.46 at
  0, 13.95 and 13.79 at 1024:** sunrpc 1.68 -> 1.49 / 1.50 (the
  refill), skb and page free on nfsd's CPUs 0.61 -> 0.43 / 0.44 (TCP
  takes the ACKs on the connection's own CPU, so most of the frees were
  there; they are now a decrement), the rings' 2.49 / 2.52 -> 2.43 /
  2.41.  No other stage moves by more than 0.04.
- **The counters**, over r1484 and r1486: 382.8 M pages kept, all but
  11,669 reused, 10,634 let go at the limit (one in 36,000), 45,455
  fills that found the head still held; at most about a thousand pages
  held in all at each run's end, far under 1024 a CPU.  The WRITE pass
  kept 5.3 M (a WRITE's reply is its head page; its payload is the
  argument pages, which the recycle does not keep), the READ pass
  270.6 M, 5,646 held at its end (88 MiB); writing 0 let all of them go
  (`evicted` 16,280, `held` 0).
- **The READ pass did not lose, as round 104's reuse did:** 82.33
  GB/s, against round 177's 82.40 at the settled setting on this boot
  (t2-r1445), the drives each 10.2 to 10.3 GB/s and 100% busy.  In
  round 104's frame: the drives read 104.58 GB/s with local fio, the
  ports send 98.31 with iperf3 `-Z`; NFS reads 82.33 at 41.34 / 41.38
  GB/s on the wire, the rings 24 and 26% busy, nfsd's CPUs 26%, the
  region at most 1,272 pages in use.  So the 1 MiB reads that lost
  with reused pages on 16 November (the NIC draining them more slowly)
  read as with fresh pages here.

**What is owed before it is kept:** holding it in `settled.sh` (so the
audit checks it) is Mike's to decide; the FIFOs give nothing back under
memory pressure (no shrinker and no idle trim: the pages a CPU held at
its last release stay until its next fill or a write of the parameter),
and the recycle has no KUnit suite.

The host is back on F1BC with the recycle at 0, at the settled setting.

## Settled at 1024, with a shrinker and a suite

Mike: "yes, do 2 and 3, and hold it at 1024".  At the tip:

- `aa8e665450a89` "SUNRPC: Let the reply page recycle's pages go under
  memory pressure" (code): a shrinker, registered when the recycle is
  first enabled, counts every FIFO's pages and lets the oldest go.  To
  reach another CPU's FIFO each has a spin lock of its own in place of
  the local lock (only its own CPU takes it, but for the shrinker and a
  write of the parameter, which now trims every FIFO directly).
- `396db9feaafa7` (KUnit interface): `struct svc_reply_recycle` in
  `net/sunrpc/svc_reply_recycle.h`, the FIFO's push, take and trim and
  the keepable check visible to the suites.
- `048bd949275ae` (KUnit tests): `sunrpc_reply_recycle`, nine cases on
  a FIFO of the test's own (`CONFIG_SUNRPC_REPLY_RECYCLE_KUNIT_TEST`).
- `settled.sh` holds `svc_reply_recycle` at 1024 in every mode; a
  sunrpc without it audits BAD (F1BC did).

[settle-recycle.sh](settle-recycle.sh) puts sunrpc 2644 (built from
`048bd949275ae`) in `updates/` with nfsd FDC9, then runs the suite,
the WRITE and READ passes (t2-r1489, r1490), the shrinker by `echo 2 >
/proc/sys/vm/drop_caches`, and one IOPS run (t2-r1491).

### The first run: the shrinker spun, fixed

`settle-recycle.sh` on sunrpc 2644, `/var/tmp/zc-run-logs/settle-recycle-178.log`:

- **The suite ran nothing:** kunit is loaded disabled ("kunit:
  disabled" at the insmod), and nfsd, which depends on it, holds it.
  [kunit-recycle.sh](kunit-recycle.sh) runs it with kunit reloaded
  enabled around nfsd, as round 175's `kunit-all.sh` does.
- **t2-r1489, WRITE pass: PASS, 77.78 GB/s**, no drive stepped down, no
  new warnings; 5.33 M pages kept, none evicted.
- **t2-r1490, READ pass: PASS, 82.36 GB/s**, no new warnings; 270.6 M
  pages kept, none evicted, 5,305 held at its end.
- **The shrinker freed all 5,305 and then spun:** the write of 2 to
  `drop_caches` ran in `do_shrink_slab()` (`_raw_spin_lock` on the
  FIFOs' locks) for 25 minutes.  The scan set `nr_scanned` to what it
  freed, and `do_shrink_slab()` counts down what is left to scan by it:
  with the FIFOs empty each scan reported 0, and the loop, which checks
  no signal, never ended.  The script was stopped by its PID, and a
  WRITE pass (t2-r1492, **PASS, 77.78 GB/s**) put pages through the
  FIFOs, which ended the loop as it began.
- **Fixed in `3efa5886d23fe`** "SUNRPC: Do not report the recycle
  shrinker's freed pages as scanned": `nr_scanned` is left as reclaim
  set it, and a scan that frees nothing returns `SHRINK_STOP`.  The
  script runs again on sunrpc AC4A, built from it (t2-r1493 to r1495),
  its shrinker step stopping it if the write has not returned in 120 s;
  then `kunit-recycle.sh`.

### Settled on AC4A

`settle-recycle.sh` again, then `kunit-recycle.sh`
(`/var/tmp/zc-run-logs/settle-recycle-178.log`,
`kunit-recycle-178.log`), sunrpc AC4A (`AC4AFEBE290C83ACFEC76D6`,
built from `3efa5886d23fe`) beside nfsd FDC9, the recycle at 1024 from
`settled.sh`:

| run | what | result |
|---|---|---|
| t2-r1493 | WRITE pass | **PASS, 77.76 GB/s**, no drive stepped down, no new warnings; 5.21 M pages kept, none evicted |
| t2-r1494 | READ pass | **PASS, 82.39 GB/s** (41.17 / 41.22, the wire 41.46 / 41.40), no new warnings; 270.7 M kept, none evicted, 5,766 held at its end |
| | shrinker | `echo 2 > drop_caches` returned in about a second: all 5,766 let go (`evicted` 0 -> 5,766, `held` 0) |
| t2-r1495 | IOPS, `settled-iops.sh` | **3.80 M IOPS** (1.91 / 1.90 M), 12.97 us of server CPU a READ, 10.48 client; mean / p99 1.40 / 2.83 ms |
| | suite | **`sunrpc_reply_recycle` 9 of 9 pass**, no kernel warning from the first step to the last |

- **The READ pass in round 104's frame:** the drives read 104.58 GB/s
  with local fio and the ports send 98.31 with iperf3 `-Z`; NFS reads
  82.39 at 41.46 / 41.40 GB/s on the wire, each drive 10.2 to 10.3 GB/s
  and 100% busy (the drives are the limit), the rings 23% busy, nfsd's
  CPUs 26%, the region at most 1,292 pages in use.
- **Three IOPS runs at 1024 now:** 3.77, 3.78, 3.80 M, against 3.55 to
  3.67 at 0 on this boot (six runs); the client 82 to 83% busy, its
  busiest CPU 91 to 96%.
- **AC4A stays in `updates/`** with nfsd FDC9, and the audit reads the
  settled setting.  A sunrpc without the recycle (F1BC and before)
  audits BAD now.

## t2-r1496: a profile at the settled recycle, to pick round 179

Mike, 23 November: "do a profile run of IOPS to pick the next round".
Round 175's `profile-place.sh` (`RTC_SNAP=1`) on AC4A and FDC9, the
recycle at 1024: **3.69 M IOPS** (1.84 / 1.85 M), p99 3.13 / 3.00 ms,
13.36 us of server CPU a READ (10.54 client), 48 CPUs at two
connections each, no new kernel warning.  The lowest of the four runs
at 1024 (3.77 to 3.80, 12.97 to 13.07 us): the recycle's own stages are
as in r1486 (sunrpc 1.51, skb and page free 0.81, 187 M pages reused),
nfsd's IPC 1.20 and 122 LLC read misses a READ as before, and the 0.5
us more is spread thinly (XFS +0.08, block +0.11, TCP receive +0.11,
RPC receive +0.10, softirq +0.06): the boot's spread between runs, not
anything new.

The leaves of nfsd's CPUs (11.83 us a READ from samples; 1% is 0.118
us), with their callers, against what was done before:

| leaves | us a READ | before |
|---|---|---|
| `down_read_trylock` + `__up_read` (`xfs_ilock_nowait`, the IOLOCK) | 0.41 | round 175: judged large, the least likely upstream |
| `handle_softirqs`, `_raw_spin_unlock_irq` (`worker_thread`, `__napi_poll`) | 0.39 + 0.21 | where interrupts are enabled again: what ran with them off, unattributed without pseudo-NMI (round 61) |
| `percpu_counter_add_batch` (`nfsd_finish_read` 0.09, `svc_xprt_recv_call` 0.06, rtc 0.07, DRC 0.04) | 0.25 | round 171, not pursued (Mike: "Not worth it"); nfsd's are already `percpu_counter_add_local` |
| `arch_counter_get_cntpct` (TCP receive, `rq_stime`, `blk_mq_start_request`, `blk_account_io_start`) | 0.22 | round 134: block `iostats` 0, no change |
| `lockref_get` (`nfsd_set_fh_dentry`) + `lockref_put_return` (`fh_put`) | 0.10 + 0.08 | **round 176's first to come back to**: the file's dentry referenced and dropped on every READ from every nfsd CPU, 4.4 LLC misses a READ |
| `nfsd_file_get` (`nfsd_file_lookup_locked`) + `nfsd_file_put` (`nfsd_rtc_read_finish`) | 0.08 + 0.07 | not taken up: the same pattern, the shared `nfsd_file`'s count |
| `_raw_spin_lock` in `__dev_xmit_skb` (the qdisc's lock) | 0.08 | round 176's fifth; pfifo_fast tried in round 135 |
| `rx_loan_copies_count` | 0.07 | round 176's second: four per-CPU adds a record on two lines |

The rings (2.50 us a READ): `handle_softirqs` 0.58, `xeu_tx_poll`
0.25, the RPS hop (`enqueue_to_backlog` 0.22, `__smp_call_single_queue`
0.12, the IPI 0.04), `tcp_wfree` 0.17, `skb_release_data` 0.13.  The
hop is rounds 165 and 166's (rings on nfsd's CPUs, dropped).
