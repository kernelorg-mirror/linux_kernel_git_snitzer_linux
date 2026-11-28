# Round 211: the client's kworkers' spin locks, then the header and the counter

Mike, 28 November: "start round 211 on the client kworkers' spin
locks", then "continue with 2 and 3 as part of 211 once part 1 is
done" (round 210's candidates 2, the READ header's cost at its
source, and 3, a design for the generation counter that keeps the
order).

## Part 1: which locks (from t2-r1871, no new run)

Round 210's client profile (`/dev/shm/zc-c161-1871.data` on the
client, 34.61 M READs in 8 s at 999 Hz, so one sample is 0.0289 us a
READ) put about 1.5 us of the kworkers' CPU a READ in spin locks.
`perf script` of every kworker sample whose leaf is
`_raw_spin_lock`, `_bh`, `_irqsave` or the queued slowpath, charged to
the first caller that is not itself a lock function:

| lock (caller) | us a READ | what it guards | tried before |
|---|---|---|---|
| the socket's `sk_lock.slock` (`release_sock` from `tcp_recvmsg`; and from the sends, 0.04 more) | 0.20 | the receive kworker against the softirq delivering into the same socket | no |
| the transport's `reserve_lock` (`xprt_alloc_slot`, `xprt_free_slot`) | 0.22 | the slot table, taken by fio's CPU and the completing kworker | round 162: preallocated slots gain nothing |
| the transport's `queue_lock` (`xprt_request_enqueue_receive`, `_transmit`, `xs_read_stream`'s lookup, `xprt_request_transmit`) | 0.18 | the receive and transmit queues | round 164's XID table took the walk, not the lock |
| the NIC queue's transmit lock (`sch_direct_xmit`) | 0.11 | one mlx5 transmit queue; a TCP socket keeps its queue while packets are in flight, so every CPU sending on a transport takes that queue's lock | no (the qdisc was, not this) |
| the client's per-procedure iostats (`rpc_count_iostats_metrics`) | 0.11 | `om_lock`, one per procedure for the whole client | round 138: per CPU, +2% IOPS inside the spread, not in the stack |
| the workqueue's pool and rq locks (`__queue_work`, `try_to_wake_up`, `process_one_work`, `pwq_dec_nr_in_flight`) | 0.11 | rpciod's and xprtiod's pools | rounds 131 to 133 (the per-CPU workqueues) |
| the O_DIRECT request's `lock` (`nfs_direct_read_completion`) and `complete()` | 0.09 | one fio READ's `nfs_direct_req` | no |
| timers (`lock_timer_base`, `__mod_timer`: TCP's and the RPC's) | 0.05 | the timer bases | no |
| the inode's `i_lock` (`nfs_refresh_inode` from `nfs3_read_done`) | 0.04 | the inode's attributes, every READ's reply | no |

That is about 1.1 us of the 1.5 named; the rest is many callers under
0.01 each.

What the table says:

- **No single lock is the 1.5 us.**  The largest three, the socket's,
  the slot table's and the transport's queues, are about 0.2 us each,
  and each is a line passed between fio's CPU, the receiving kworker
  and the softirq, since all three touch the same transport.
- **Two have not been tried and are plain to state:**
  - the NIC transmit queue's lock: a transport's sends come from
    whichever CPU runs the kworker, but the socket keeps one transmit
    queue while it has packets in flight, so the per-CPU queues XPS
    sets up do not apply;
  - the socket lock in `release_sock()` after each receive: the
    receive kworker and the softirq contend for it on every record.
- **Both point the same way**: the work for one transport spread over
  many CPUs.  Where a transport's kworkers run (rpciod and xprtiod are
  per CPU since round 133) decides how many CPUs share each of these
  lines.

## Part 1: the transports' CPU placement, a loss (28 November, 21:50 to 22:00)

Mike: "try the transport's CPU placement first".  For IOPS runs the
receive work already stays on the CPU that took the interrupt
(`settled-iops.sh`: rpciod per CPU, xprtiod at scope `cpu`, strict),
so what spreads a transport is the choice of transport: a job's READs
round-robin over its mount's 12 connections, about 6 fio CPUs and the
receiving CPU on each.  The client's sunrpc already has the other
choice, `sunrpc.nconnect_percpu=Y` (each CPU on a connection of its
own, fixed at load; round 136 measured it only for WRITEs, 74.5 to
74.9 GB/s).  `settled.sh` now takes `EXP_CLI_MOD` to hold a run to it,
as it takes `EXP_CLI_WQ`.  [ab-pcpu.sh](ab-pcpu.sh), B (N) against P
(Y), set by a client `/etc/modprobe.d/zc-211-pcpu.conf` removed after;
stopped after its third run (Mike: "stop after t2-r1874").

| run | arm | IOPS | a / b M | p99 ms a / b | server us a READ | client us a READ | client busy (busiest) |
|---|---|---|---|---|---|---|---|
| `t2-r1872` | B | 4.36 M | 2.17 / 2.19 | 2.83 / 2.87 | 11.60 | 9.91 | 90% (95%) |
| `t2-r1873` | P | **2.57 M** | 1.29 / 1.28 | 4.05 / 4.08 | 11.95 | **14.75** | 79% (100%) |
| `t2-r1874` | B | 4.38 M | 2.14 / 2.25 | 2.80 / 2.74 | 11.69 | 9.97 | 91% (96%) |

**The per-CPU choice costs 41% of IOPS and 49% more of the client's
CPU a READ**, the client's busiest CPU at 100% and the server idle at
48%: some CPUs and their connections carry far more than others.  Not
kept, and not profiled (the run was stopped).  The client is on N and
its file is gone; the setting audits clean after.  Of the locks above,
the remaining untried two (the NIC queue's and the socket's) are left
for later.

## Part 2: the header's cost at its source

From round 210's profile, the header's cost (0.18 us, now at
`nfs_direct_pgio_init`'s `atomic_inc()`) is the stores into a header
whose lines are elsewhere.  The header (`nfs_readhdr_alloc()`,
`kmem_cache_zalloc()`) is 960 bytes, 15 lines, set up on fio's CPU and
written and freed on the CPU that completes it, so the slab hands fio's
CPU lines last written on another; any allocator does the same while
setup and completion run on different CPUs.

What setup writes anyway (the layout from build 553's `nfs.ko` BTF):
the header's own fields (lines 0 to 2), the `rpc_task` (lines 2 to 5,
which `rpc_init_task()` `memset`s again), `nfs_fattr_init()`'s fields
(lines 5 and 9), `nfs_pgio_rpcsetup()`'s `args` and `res` (lines 10
to 12) and the page array (13, 14).  **Only lines 6 to 8, the middle
of the `nfs_fattr`, are written at setup by the zeroing alone**, and
the reply's decode writes them on the completing CPU anyway.  Not
zeroing them would save 3 of the 15 lines, about 0.04 us a READ, for
an audit of every field the code expects zeroed.  **Not worth a change
on its own**; the rest of the cost goes only if setup and completion
run on one CPU, which part 1 shows is not to be had by the transport
choice.

## Part 3: the generation counter, a design that keeps the order

Round 208 found the counter's shared line costs about 0.2 us a READ
and that reading it instead of incrementing it gives ties.  What keeps
today's order (an RPC that starts later has a larger number than every
barrier before it) without a shared write is a clock that every CPU
reads alike: take the number from `ktime_get_ns()`, CLOCK_MONOTONIC,
at an RPC's start and at a barrier.

- A barrier taken after an RPC started reads a later time, and an RPC
  started after a barrier a later one: the order is today's.
- A tie needs two CPUs to read the same nanosecond, and `>` then holds
  the reply back as today's code does a reply that is not newer.
- The cost is a clock read (tens of ns) where the counter's line costs
  about 230.
- It rests on CLOCK_MONOTONIC never going back between CPUs, which the
  timekeeping core keeps on x86 with a stable TSC and on arm64 with the
  architected timer; `nfs_inode_attrs_cmp_generic()`'s wrap check
  compares against the clock instead of the counter.

To be decided with Mike before any code.

## Part 3: the clock's A/B (28 November, 22:03 to 22:21)

Mike: "yes, build the clock-based change and A/B it".  `b15d858f0e062`
"NFS: Take the attribute generation from the monotonic clock" (W=1
clean), as it was before its 32-bit part was added:
`nfs_inc_attr_generation_counter()` and the read beside it return
`ktime_get_ns()`, the counter is gone.  K is the client's
`updates/` stack with it, built with `cbuild136.sh` in
`/root/zc-ckern/HK` (nfs `36757E32D3419F98532CEED`, the other 16
modules B's).  [ab-clock.sh](ab-clock.sh), B K B K, then a client
profile on K; the client back on B after, K not installed.

| run | arm | IOPS | a / b M | p99 ms a / b | server us a READ | client us a READ | client busy (busiest) |
|---|---|---|---|---|---|---|---|
| `t2-r1877` | B | 4.28 M | 2.14 / 2.14 | 2.90 / 2.90 | 11.66 | 10.09 | 90% (96%) |
| `t2-r1878` | K | 4.39 M | 2.18 / 2.20 | 2.80 / 2.83 | 11.37 | 9.73 | 89% (94%) |
| `t2-r1879` | B | 4.25 M | 2.08 / 2.18 | 2.90 / 2.87 | 11.60 | 10.16 | 90% (100%) |
| `t2-r1880` | K | 4.44 M | 2.21 / 2.23 | 2.80 / 2.83 | 10.95 | 9.73 | 90% (99%) |
| mean | B | 4.27 M | | | 11.63 | 10.13 | |
| mean | K | **4.42 M (+3.5%)** | | | 11.16 | **9.73** | |
| `t2-r1881` | K, profiled | 4.31 M | 2.13 / 2.18 | 2.90 / 2.87 | 11.58 | 9.91 | 89% (100%) |

**Both of K's runs are above both of B's**, with 0.40 us less of the
client's CPU a READ and a shorter p99 in both: the gain of round 208's
read-only counter (4.44 M, 0.52 us), with today's order kept.  In
t2-r1881's fio samples `nfs_fattr_init` is no longer listed, and
`ktime_get` costs 0.030 us a READ (1.24%).  No new kernel warning.

One thing to settle before it goes upstream: `gencount` is an
`unsigned long`, so on a 32-bit kernel the nanoseconds wrap every 4.3
s and `nfs_inode_attrs_cmp_generic()`'s signed difference misorders two
readings more than 2.1 s apart.  A 64-bit client is unaffected.

The passes on K ([passes-clock.sh](passes-clock.sh), 22:40 to 22:50):
the WRITE pass t2-r1882 **78.85 GB/s PASS**, no drive stepped down; the
READ pass t2-r1883 **81.17 GB/s PASS**, 78% of what the drives read
with local fio (104.58) and 83% of what the ports send with iperf3
(98.31); no new kernel warning in either.  The client back on its
`updates/` stack after, the setting audited clean.

**Kept, in the client's `updates/` since 28 November, 23:00** (Mike:
"yes, install in client's updates/ and write the README"): the stack
built with `cbuild136.sh` in `/root/zc-ckern/HC` from `0474c66d0e5fc`
with `ac8e88107b21d` and `b15d858f0e062`, nfs
`BAEFCB8C7FD2E88CCFB896C` (K's, `36757E32D3419F98532CEED`, lacked the
32-bit part, which changes the source and not the 64-bit code; the
build also predates the counter's `____cacheline_aligned_in_smp`, put
back in the 32-bit part afterwards, so a build from `b15d858f0e062`
gives another srcversion for the same 64-bit code), the
other 16 modules as before.  The stack before, nfs
`3CA0F76EBA5CA58A299C280`, is kept in
`/root/zc-ckern/updates-b44504fc86054/`.  `COMMIT` and `README` beside
the modules say what they are and how to go back.  Loaded by
`cswap131.sh stock`; the setting audits clean.

## The clock on 32-bit kernels, and on coarse clocks (28 November)

Mike: "look at how best to fix 32bit clients", then "yes, write option
1 and the coarse-clock design".

**32 bits: in `b15d858f0e062` since 28 November, late** (Mike: "fold
commit ... too", with the clock; it was a commit of its own, "NFS: Keep
counting attribute generations where a long is 32 bits"). In 32 bits the
nanoseconds wrap every 4.3 s, and `nfs_inode_attrs_cmp_generic()`'s
second test (the inode's generation ahead of the current one, meant for
a wrapped counter) then takes any reply that comes more than 2.1 s after
the inode's attributes were set as newer: a slow or retransmitted reply
overwrites newer attributes, the race the generation is there to stop.
The commit keeps the atomic counter where `BITS_PER_LONG` is 32, as it
was before the clock, its `____cacheline_aligned_in_smp` included (left
out at first, and put back on Mike's question). Of the three ways
considered it is the one that changes nothing but `inode.c`: a `u64`
generation everywhere touches about ten files, grows `nfs_inode` and
`nfs_fattr` on 32-bit and tears the lockless `READ_ONCE()`s of
`attr_gencount` there; a coarser clock still wraps. W=1 clean for 64-bit
arm64 (calls `ktime_get`, no counter) and 32-bit RISC-V
(`rv32_defconfig`, LLVM: holds the counter; this host's clang has no
32-bit ARM target). It changes nothing on the client, so the A/B and the
passes on K stand.

**Coarse clocks: a design, not written.**  The clock keeps today's
order only while it advances between any two readings one of which
comes after the other: on one CPU, two readings are a clock read apart
(20 ns or more); across CPUs, one cache line's move apart (40 ns or
more).  A TSC or arm64's architected timer steps in nanoseconds, HPET
(70 ns) and the ACPI PM timer (280 ns) take longer than a step to read,
so each of them does.  The jiffies clocksource, and the 32 kHz counters
of some older SoCs, do not: there a barrier and the RPC started after
it in the same tick tie, and the RPC's reply is marked invalid instead
of applied.

What does not fix it without a shared write:

- **A floor that only barriers write** (an RPC starts at the larger of
  the clock and the floor): barriers are not rare.
  `nfs_writeback_update_inode()` sets one for every WRITE's reply, as
  does `nfs_update_inode()` for every reply that changes the
  attributes, so a WRITE workload writes the floor's line as it writes
  the counter's today.
- **A per-CPU guard** (each CPU's next generation larger than its
  last): on a coarse clock it runs a CPU's numbers ahead of the clock,
  and another CPU's later reading then compares older.
- **Spare low bits for barriers**: a barrier has to be newer than an
  RPC started before it in the same tick and older than one started
  after; no fixed bit does both.

So the design is to **choose the counter whenever the clock is
coarse**:

- Use the clock only while high-resolution timers are active
  (`hrtimer_resolution == 1`, exported and read-mostly).  Once a tick
  is one-shot, the clocksource core selects only clocksources marked
  `CLOCK_SOURCE_VALID_FOR_HRES`, so jiffies cannot come back.  Before
  that, and on kernels without `CONFIG_HIGH_RES_TIMERS`, count.
- The change from counting to the clock is in order: the counter has
  counted fewer generations than the clock's nanoseconds since boot, so
  every generation after the change is newer than every one before it.
  There is no change back, since high-resolution mode is never left.
- Against a clocksource marked valid for high resolution that steps in
  tens of microseconds (the 32 kHz case), add a check at module load:
  take some thousands of pairs of back-to-back readings, and if any
  pair is equal, count for the life of the module.
- The cost on the hot path is one read of `hrtimer_resolution`, on a
  line no CPU writes after boot.

**Set aside (Mike, 28 November: "ignore the coarse-clock issue, 32bit
is increasingly irrelevant"):** the gate is not to be written, and the
coarse-clock case is not to be raised again as work owed.
