# Round 264: the client's rpciod and xprtiod round trips

## Why

Mike, 3 December: "do 3 additional unprofiled IOPS passes, and then
start a round to cut the client's rpciod and xprtiod round trips".
IOPS is the client's CPU (round 263: 90% busy, the busiest CPU 98 to
100%, the server 73%), and every named lock and setting on the
client's path has been tried (rounds 227 and 228).  What is left is
the path's shape: in round 263's profile (t2-r2191) the kworkers take
7.29 of the client's 10.13 us a 4 KiB READ, fio 2.37; by stage the
scheduler and wakeups 0.74, the workqueue 0.63.

## What was done before

- **rpciod per CPU** (`ccaaf769083fe`, David Flynn), **xprtiod at
  scope `cpu`** (round 112, `settled-iops.sh`), nfsiod sharing its
  pools (round 112): the workqueue pools' locks, IOPS.md.
- **The first leg in the caller** (`50eee8803afc5`,
  `RPC_TASK_INLINE_OK`): an O_DIRECT READ's first FSM leg (encode,
  transmit) runs in the submitter instead of on rpciod, but not for a
  NOWAIT READ (`NFS_IOHDR_NOWAIT`), and io_uring issues every READ
  NOWAIT first (IOPS.md, "io_uring and `50eee8803afc5`"): at IOPS the
  first leg still goes to rpciod.
- **A sent task handed from sending to pending without a requeue**
  (`ba5642ee4cac2`): one rpciod trip fewer.
- **Rounds 131 to 133:** the call counters per CPU.  **Round 211:** one
  CPU a transport (`nconnect_percpu`): -41% of IOPS, dropped.

## Step 1: count the trips (no code)

[`trips264.sh`](trips264.sh): an IOPS run (`settled-iops.sh`, nfs4k.sh
at iodepth 96) with [`trips264.bt`](trips264.bt) on the client for 8 s:
every work item queued, by workqueue and function, context switches,
`rpc_run_task`, `rpc_async_schedule`, `rpc_async_release`, xprtiod's
receive, and io-wq's submissions, each against the client's READ calls
in the window.  The probes cost the client CPU, so its IOPS are not
compared.

Then, from the counts, step 2 names which trip to cut first and how;
the candidates as the code stands:

1. **A NOWAIT READ's first leg in the caller**: what keeps it on rpciod
   is that a NOWAIT submitter must not block; the leg could run inline
   when it would not (the transport's send lock and the socket free),
   and go to rpciod as now otherwise.
2. **The reply's leg on the receiving worker**: xprtiod finds the reply
   and wakes the task onto rpciod (`rpc_make_runnable()` queues
   `rpc_async_schedule`), which decodes and completes it; xprtiod could
   run that leg itself.
3. **The release on nfsiod** (`rpc_async_release`), if it is still a
   trip a READ.

## Results

### The three unprofiled IOPS runs (round 263's request)

| run | stack | M IOPS (ports a / b) | p99 ms a / b | client busy (busiest) |
|---|---|---|---|---|
| t2-r2194 | H259 | 4.39 (2.24 / 2.16) | 2.87 / 3.03 | 91% (99%) |
| t2-r2195 | H259 | 4.40 (2.24 / 2.17) | 2.83 / 3.00 | 90% (100%) |
| t2-r2196 | H259 | 4.49 (2.27 / 2.22) | 2.74 / 2.90 | 91% (100%) |

With t2-r2192's 4.46: H259 reads 4.39 to 4.49 M unprofiled.

### H255 against H259 ([`ab264.sh`](ab264.sh), 03:29 to 03:42)

Mike: "yikes, still low.. we were solidly over 4.5".  A is H255
(round 255's stack, its audit held to its lack of
`direct_write_batching` by `EXP_CLI_MOD`), B H259:

| run | arm | M IOPS (ports a / b) | p99 ms a / b | client busy (busiest) |
|---|---|---|---|---|
| t2-r2197 | A, H255 | 4.45 (2.23 / 2.22) | 2.87 / 2.87 | 90% (99%) |
| t2-r2198 | B, H259 | 4.42 (2.26 / 2.17) | 2.83 / 2.90 | 90% (98%) |
| t2-r2199 | B, H259 | 4.50 (2.26 / 2.24) | 2.87 / 2.83 | 91% (96%) |
| t2-r2200 | A, H255 | 4.50 (2.29 / 2.21) | 2.70 / 2.90 | 90% (98%) |

No new kernel warning; the client left on H259.  **The same: H255 4.48
on average, H259 4.46.**  Rounds 258 and 259 cost IOPS nothing (no 4
KiB READ batches, round 263).  What reads lower is the rig on any of
our stacks:

| rounds | the client's NFS stack | M IOPS |
|---|---|---|
| 240, 241 (1 and 2 December) | 559's own modules | 4.41 to 4.57 |
| 243 (2 December, early) | 559's own modules | 4.55 to 4.66 |
| 250 | H250b (O: batching off) | O 4.46, 4.47; B 4.47, 4.61 |
| 255 | H250b and H255 | 4.35 to 4.55 |
| 263 and 264 (today) | H255 and H259 | 4.39 to 4.50 |

The step is between round 243 and round 250, and round 250's O arm
(batching off) has it: when the client went from 559's own modules to
a stack built on the client with `cbuild136.sh`.  The build's compiler
is not it: gcc 11.5.0 for both (the kernel's package 11.5.0-17, the
client's 11.5.0-5), `-O2`, retpolines, no LTO; only the package
release and pahole differ.  An A/B of 559's own modules against H259
would say whether the build is the step at all.

### 559's own modules against H259 ([`ab264s.sh`](ab264s.sh), 03:49 to 04:02)

Mike: "ok, do the A/B before round 264's trip count".  S is 559's own
NFS client modules (the module root `/root/zc-ckern/R559/root`: the
rpm's `kernel/` tree, nothing in `updates/`; nfs D6C9, sunrpc 85BF), B
H259:

| run | arm | M IOPS (ports a / b) | p99 ms a / b | client busy (busiest) |
|---|---|---|---|---|
| t2-r2201 | S, 559's own | 4.46 (2.25 / 2.21) | 2.83 / 2.87 | 90% (98%) |
| t2-r2202 | B, H259 | 4.41 (2.21 / 2.21) | 2.87 / 2.87 | 91% (98%) |
| t2-r2203 | B, H259 | 4.37 (2.22 / 2.14) | 2.87 / 2.97 | 90% (98%) |
| t2-r2204 | S, 559's own | 4.43 (2.23 / 2.20) | 2.87 / 2.90 | 91% (95%) |

No new kernel warning; the client left on H259.  S 4.45 on average, B
4.39: S ahead in both pairs by 0.05 to 0.06 (about 1%, inside a run's
spread), and **559's own modules read 4.45, not round 243's 4.55 to
4.66**: the step since round 243 is not the client's stack.

**What else was looked at:**

- **Trims:** `twoport.sh` trimmed every drive before every run until
  `0debd7c3398ee` (2 December, 22:40), so rounds 243, 250 and 255 all
  trimmed: round 250's batching-off runs read 4.46 and 4.47 trimmed,
  and today's untrimmed runs read as round 255's trimmed did.  Not it.
- **xeu:** round 243's runs had xeu 472A from `updates/` (labelled
  Release 17); today's are the Release 18 RPM, the same srcversion 472A.
  Not it.
- **The settled setting:** the audits of t2-r2093 (round 243's 4.66)
  and t2-r2204 differ only in those labels and in `gso_max`, which
  t2-r2093's arm held at 262144 and the setting now holds itself.
- **The boots:** both hosts are on the boots of 1 December evening (the
  client 19:22, tardis2 19:52), before round 243.

So the client stack, trims, xeu and the audited setting are ruled out;
what is left is state the audit does not see.  Rounds 240 and 241 (1
and 2 December) read 4.41 to 4.57 on 559's own modules, so round 243's
4.62 to 4.66 may be the high end of the runs as much as today's are the
low end.

### Step 1: the trips counted (t2-r2205, 04:22)

[`trips264.sh`](trips264.sh) `2205`, H259: 4.07 M IOPS with the probes
(not compared), no new kernel warning.  In the 8 s window
(`/var/tmp/zc-run-logs/t2-r2205/trips264.txt`), 34.01 M RPC tasks
started (`rpc_run_task`), so a READ:

| work item | workqueue | queued | a READ | what it is |
|---|---|---|---|---|
| `rpc_async_schedule` | rpciod | 64.15 M | **1.89** | the first leg (encode, send) and the reply's (decode, complete) |
| `rpc_async_release` | nfsiod | 32.07 M | **0.94** | the task's final release, the READ's completion to io_uring in it |
| `xs_stream_data_receive_workfn` | xprtiod | 3.19 M | 0.094 | one receive reads about 11 replies |
| `tcp_tsq_workfn` | events_bh | 1.80 M | 0.053 | |
| everything else | | under 0.2 M | | mlx5's DIM and command work, vm, timers |

Run: `rpc_async_schedule` 67.50 M (1.98 a READ), `rpc_async_release`
33.45 M; io-wq submissions 0 (no NOWAIT READ refused); context
switches 20.70 M (0.61 a READ: the workers take several items a wake).

**Where the three come from:**

- **The first leg on rpciod:** `nfs_initiate_pgio()` sets
  `RPC_TASK_INLINE_OK` only for a header that is not NOWAIT ("a NOWAIT
  submitter must not block"), and io_uring issues every READ NOWAIT
  first: the encode and send go to rpciod, one trip a READ.
- **The reply's leg on rpciod:** xprtiod finds the reply and wakes the
  task (`rpc_make_runnable()` queues `rpc_async_schedule`).
- **The release on nfsiod:** `rpc_release_task()` →
  `rpc_final_put_task(task, task->tk_workqueue)`, nfsiod for every pgio
  task (`nfs_initiate_pgio()`'s `.workqueue`), so the header's release,
  `nfs_direct_read_completion()` and the iocb's completion run there.

## Step 2, proposed: each trip's prize, measured before any real change

Round 263's profile gives the workqueue 0.63 and the scheduler 0.74 us
of the client's 10.13 a READ, for about three trips: some 0.4 us a trip
before what the hand-off costs in moving the task's lines between CPUs.
So each is measured first, with a test build that skips it outright
(not safe to keep), IOPS interleaved against H259:

- **T1, the NOWAIT first leg inline:** `RPC_TASK_INLINE_OK` for a NOWAIT
  header too.  Unsafe as it stands: the leg can sleep (`lock_sock()` in
  the send), which a NOWAIT submitter may not.
- **T2, the release inline:** the final put of a direct I/O pgio task
  run where it drops (the reply's leg on rpciod) instead of on nfsiod.
  Unsafe as it stands until every release callback is shown not to
  sleep or take what rpciod holds.

If either is worth it, the real change is designed for it.

### Step 2 on loopback: the plan (3 December, 16:35)

Mike, 3 December: "yes, build T1 and T2 and run the A/B, but only do so
with loopback mount on tardis2.  I have yielded the 106 client to a
coworker for the day".  106 is booted into another kernel
(`7.4.0-rc1-dcA+`) and is not touched: `settled.sh` gained
`AUDIT_CLIENT=0` to leave it out of the audit.

Both trips are decided in nfs.ko alone (`tk_workqueue` is read only by
the final release), so one test build carries both behind a switch read
at every `nfs_initiate_pgio()`: [`trip-test.patch`](trip-test.patch),
`nfs.direct_trip_test`, bit 0 T1 (`RPC_TASK_INLINE_OK` for a NOWAIT
direct header too), bit 1 T2 (`.workqueue = NULL` for a direct header,
so the release runs where the last reference drops).  Built on tardis2
from HEAD's `fs/nfs` (H259's, `313782f85c03b`) into
`/var/tmp/zc-run-logs/nfs-264-T`: nfs `DDBAD76B8EBD1063F44CDAC`, no
warnings.  Never on the branch.

[`ab264l.sh`](ab264l.sh): tardis2 reads its own eight drives' kept
`f-*` files over RPC, each drive exported to `127.0.0.0/8` and mounted
from its own address (127.0.0.231 to .238, an `nfs_client` each, as
`SRV_ALIAS=1`), NFSv3, nconnect 4, LOCALIO off, batching on; fio 16
jobs on CPUs 0-7 and 56-63 (away from nfsd's 8-55), 4 KiB random READs
on io_uring with registered buffers, iodepth 64; nfsd at the rest
setting.  One load and one set of mounts, the arm switched between runs:

1. Each arm's trips counted with `trips264.bt`: T1 must take
   `rpc_async_schedule` from about 2 a READ to about 1, T2
   `rpc_async_release` to about 0, or nothing after.
2. 0 1 2 3 3 2 1 0, 25 s each: IOPS, the whole host's cycles a READ
   (client and server both, so a client saving shows diluted), busy.

Client and server share the host's CPUs, so the rate is not 106's; what
decides is each arm against 0 in the same pair, cycles a READ first.  A
trip worth chasing shows as fewer cycles a READ in both pairs and IOPS
not lower; one that shows nothing is not chased on 106 either.

### Step 2 on loopback: the results (16:34 to 16:41)

Log `/var/tmp/zc-run-logs/ab264l.log`, runs in
`/var/tmp/zc-run-logs/ab264l/`.  No fio error, no new kernel warning;
after it no NFS client module loaded, the 127.0.0.0/8 exports gone,
and the audit at rest the settled setting.

**The trips counted (8 s with `trips264.bt`, probed rates):** loopback
has 106's shape, and each arm takes away exactly its trip:

| arm | rpciod a READ | nfsiod a READ | io-wq | M IOPS probed |
|---|---|---|---|---|
| 0, H259 | 1.90 | 0.90 | 0 | 1.284 |
| 1, T1 | **0.96** | 0.92 | 0 | 1.304 |
| 2, T2 | 1.89 | **0.00** | 0 | 1.327 |
| 3, both | **0.95** | **0.00** | 0 | 1.333 |

**The A/B, 0 1 2 3 3 2 1 0, unprobed:**

| arm | runs, M IOPS | k cycles a READ, whole host | host busy | fio's CPUs |
|---|---|---|---|---|
| 0, H259 | 1.533, 1.532 | 64.42, 64.31 | 74.8, 74.4% | 97, 96% |
| 1, T1 | 1.423, 1.417 (**-7.4%**) | 71.88, 72.14 (**+11.8%**) | 74.5, 74.3% | 94, 94% |
| 2, T2 | 1.562, 1.562 (**+1.9%**) | 58.77, 58.52 (**-8.9%**) | 69.1, 68.7% | 97, 96% |
| 3, both | 1.420, 1.414 (-7.5%) | 69.16, 69.47 (+7.6%) | 70.6, 70.8% | 94, 94% |

Each pair agrees within 0.5%.

- **T2 (the release where it drops) is worth having:** 5.7 k fewer
  cycles a READ over the whole host, 6 points less busy, and IOPS
  higher, though fio's CPUs are full.  The nfsiod trip costs much more
  than step 1's estimate of about 0.4 us: the queue and wake, a
  context switch on another CPU, and the task's and header's lines
  moved there, all saved together.  Arm 3 is arm 1's figure less about
  T2's saving, so the two add.
- **T1 (the NOWAIT first leg in the submitter) costs:** 7.6 k more
  cycles a READ and 7% fewer IOPS.  Sending from fio's 16 CPUs makes
  them contend for the transport and socket where rpciod's workers send
  in batches, and puts the send on CPUs already at 97%.  Not chased.

What these are not: client and server share tardis2's 64 Neoverse-N2
CPUs, so the cycles are the two together and the rate is not 106's;
106's client (x86, 10.1 us a READ in round 263) has to show T2's saving
for itself.  Nothing was kept: the build is a test build, tardis2's
modules and setting are as before, and 106 was not touched, so no WRITE
or READ pass is owed.

**Next, proposed:** T2 made safe, as a real change for the branch.
`.workqueue = NULL` sends every direct I/O release to wherever the last
put happens: on rpciod as the reply's leg ends (what was measured), but
also to the submitter when its own `rpc_put_task_async()` is last, and
everything `nfs_pgio_release()` reaches (the completion, the iocb's
`ki_complete`, the dreq's last put) must be shown not to sleep or take
what rpciod or the submitter holds.  Then it is measured on 106 when
Mike has it back.

## Step 3: T2 made safe

Mike, 3 December: "I authorize it.  In fact, use ultracode with fable
and opus in workers to cover as much ground as you can with verifying
no sleeping and no lock that rpciod or the submitter holds", and
"you'll need to also verify completion with LOCALIO usage (loopback
with localio_enabled=Y)".

### The audit (17:25 to 18:10, reading only)

36 workers: eight dimensions, each read by a Fable and an Opus worker
on their own (where the last reference can drop; the READ release; the
WRITE release; what the iocb's completion and the request's last put
reach; self-deadlock, reclaim and latency on rpciod; pNFS and NFSv4;
LOCALIO; history and alternatives), each report then attacked by the
other model, then a design from each model and each design attacked by
the other.  What it found, the designs and the critiques are in
[`audit/`](audit/).

**The test patch (`hdr->dreq` gets no workqueue) must not be a
commit.**  Where the release runs is never atomic and never under a
lock of rpciod's: it is the worker that ends the reply's leg (rpciod,
or xprtiod when the leg was woken off the transport's send queue), or
the submitter's own `rpc_put_task_async()` when the task has ended
first.  The trouble is what the release reaches:

- **The last reference to the open context** (confirmed by all 16):
  the completion tells the application its I/O is done before the
  header and the request drop their references, so the file can be
  closed, or a synchronous reader killed, by then, and the release
  drops the last one: the NFSv4 CLOSE, the last `dput()` and `iput()`
  (a delegation or layout returned and waited for), `nfs_close_local_fh()`
  and `deactivate_super()`, on the workqueue those wait on.  It is what
  `32bfb5c0f495d` and `101070ca2fe67` made nfsiod for.
- **pNFS** (confirmed): flexfiles and filelayout send their DS I/O
  through `nfs_initiate_pgio()` too, and their release resends through
  the layout (a LAYOUTGET waited for) and drops the layout segment and
  the DS client (`42f86b44a4d35`).
- **WRITEs:** the completion takes the inode's `commit_mutex` and may
  finish a whole request's batches; not measured, so left alone.
- **LOCALIO** (both models, confirmed): a header that goes local
  returns into `nfs_local_doio()` before `rpc_run_task()` and nothing
  in `localio.c` reads `tk_workqueue`, so the change cannot reach a
  local completion.  It reaches a LOCALIO mount through the headers
  that go by RPC there: with `localio_direct_request_batching=N`, the
  default, a batched READ that is not NOWAIT; I/O before the probe
  answers; I/O after `localio_enabled` is cleared.  So a loopback run
  must count the headers by route, or it passes on nothing.
- Refuted in review: that the release runs inside the inline first leg
  (the count is 2 there: it only completes), and that aio's `fput()`
  runs on the worker (a kthread's is deferred).

**The shape kept**, the nfs-only design ([`audit/design-nfs-only.md`](audit/design-nfs-only.md)):
an O_DIRECT READ sent to the MDS by the generic code, on a server with
no layout driver, and not swap, gets no workqueue and a release of its
own, which takes the header's reference to the open context, runs the
completion, and drops that reference last with
`put_nfs_open_context_async()`: no reference dropped inside the
completion can then be the last, and a last one goes to nfsiod as
before.  WRITEs, pNFS, swap and the page cache keep nfsiod.  The other
design ([`audit/design-sunrpc-flag.md`](audit/design-sunrpc-flag.md))
adds a flag to sunrpc so that only a worker releases in place and the
submitter's put still goes to nfsiod; it needs sunrpc and, on a server,
the whole stack rebuilt, and both critiques found the submitter's
release safe for these READs (their one submitter,
`nfs_direct_read_schedule_iovec()`, holds an I/O reference on the
request, so nothing is completed under its locks), so it is not taken.

**The commit:** `36cec58f5e8ea` ("NFS: Release an O_DIRECT READ's RPC
task where its reply is handled"), `fs/nfs/pagelist.c` and a
`pnfs_enabled_sb()` stub for kernels without NFSv4 in `fs/nfs/pnfs.h`.
Built on tardis2 into `/var/tmp/zc-run-logs/nfs-264-R` with `W=1`: nfs
`2920106075FB3DC5476BAFB`, no warning; checkpatch quiet.

**Left open, outside the commit:**

- nfs.ko's text still running on an RPC worker after the last
  superblock reference: `exit_nfs_fs()` waits with
  `synchronize_rcu_tasks()` only under `CONFIG_NFS_LOCALIO` (set here);
  the same exposure `nfs4_delegreturn_release()` has today.
- In-kernel iocb completions (loop, nvmet, cachefiles on an NFS file)
  now run on the per-CPU rpciod worker: latency only, not read.
- `RPC_TASK_INLINE_OK` for a swap-in READ under the mmap lock
  contradicts its own comment; it predates this round.
- No lockdep or `DEBUG_ATOMIC_SLEEP` kernel is run here: the probes
  below stand in for it.

### The checks, on loopback: the plan

[`check264.sh`](check264.sh), R the commit's build, T step 2's test
build with `direct_trip_test=2` as the control:

1. R, LOCALIO off: 4 KiB, 256 KiB and 1 MiB files written with crc32c
   and read back verified on io_uring with registered buffers,
   io_uring, libaio and psync, probed: where
   `nfs_direct_read_completion()` runs (by its stack), whether the new
   release is ever switched out not runnable, where the last put of an
   open context runs.
2. R, LOCALIO on, `localio_direct_request_batching` N and Y: the same,
   the headers counted by route.
3. R on NFSv4.2: 256 KiB.
4. Readers killed with RPCs in flight, 80 times an arm, and the umount
   timed: on R no last put of a context under an RPC worker; on T it is
   expected, which shows the probe would see it.

Then the rate: R against H259's build, as step 2 ran.

### The checks: the first run (18:10), stopped by its own probe

Log `/var/tmp/zc-run-logs/check264-run1.log`.  Step 1's twelve reads
(4 KiB, 256 KiB, 1 MiB on the four engines, LOCALIO off) all verified,
every completion on an RPC worker but for 3 of 180,224 in the submitter,
none on nfsiod, no new kernel warning.  But the probe reported sleeps in
the release, and the script stopped after step 1 as written.  They are
the probe's: its kprobe on `nfs_pgio_direct_read_release()` counted each
call twice and its kretprobe left the mark set (the marks still set at
exit show it), so the worker's later sleeps, idle in `worker_thread()`
and in `lock_sock()` sending other tasks, were counted as in the
release.  The probe now uses fentry and fexit; run again from the start.

### The checks: the second run (18:12 to 18:19), steps 1 and 2 good

Log `/var/tmp/zc-run-logs/check264-run2.log`.  Every read verified, no
new kernel warning, and with fentry the release's count is the READs'
and its sleeps 0.  The script stopped after step 2 on one "sleep" in
the killed readers on the LOCALIO mount, which is a preemption (from an
interrupt in `mod_node_page_state()`; a preempted task is switched out
with a state that is not 0 too).  The probe now sets preemptions aside;
run again from the start, and the table is that run's.  What this run
showed of the routes on a LOCALIO mount, which the third repeats:
with `localio_direct_request_batching=N` 4 KiB reads all go local, 256
KiB and 1 MiB reads go by RPC but for io_uring's NOWAIT ones from a
registered buffer (and 64 of 4096 on plain io_uring); with Y everything
goes local.

### `pnfs_enabled_sb()` dropped (18:25)

Mike: "pnfs_enabled_sb() is just a stub to return 0.. not clear what
the intent there is", then "yes, go with option 1: drop
pnfs_enabled_sb() and the stub".  The test kept every READ on a mount
with a layout driver on nfsiod, and needed a stub for kernels without
NFSv4.  It was wider than safety needs: a layout driver's READs to a
data server have the driver's own call_ops, which the test on
`nfs_pgio_common_ops` already leaves alone.  Read before dropping it:
what a layout driver changes for a READ sent to the MDS by the generic
code is `release_ds_info()` on the request (no commit array for a READ:
flexfiles returns at once, the files layout takes `i_lock` around an
empty list) and a second submitter, the driver sending a failed READ
again through the MDS, whose failed header holds its own I/O reference
until its release.  `44253fd35898c` ("NFS: Release an O_DIRECT READ to
a pNFS server's MDS in place too"), a follow-up at the tip, to fold
into `36cec58f5e8ea` at the next regroup; the two together change
`fs/nfs/pagelist.c` alone.  Build `/var/tmp/zc-run-logs/nfs-264-R2`,
nfs `C9614F673C2A73294AAFD15`, `W=1`, no warning.

**Flexfiles gains almost nothing from this** (Mike: "so wait, this
change doesn't benefit flexfiles?"): its READs to the data servers,
nearly all of its I/O, keep nfsiod, since `ff_layout_read_release()`
may resend through the layout and wait.  Only its READs through the MDS
are released in place.  The same saving there needs flexfiles' release
split (the good case in place, a resend or a last put to nfsiod), which
is not designed, and there is no pNFS server on this rig.

### The checks: the third run (18:20 to 18:27), on nfs 2920

Log `/var/tmp/zc-run-logs/check264-run3.log`.  Steps 1, 4a and 2 all
passed (every read verified, no sleep in the release, no last context
put under an RPC worker, no new kernel warning); step 3 did not start,
since `nfsv4.ko` needs `nfsidmap.ko` loaded first, and the control did
not run.  The script loads it now and runs the final build; the table
is the fourth run's.

### The checks: the fifth run (18:35 to 18:42), on the final build: PASS

Log `/var/tmp/zc-run-logs/check264.log`, nfs C961 (`36cec58f5e8ea` and
`44253fd35898c`), NFSv3.  `check264 PASS`: 36 reads written and read
back verified, none failed; no new kernel warning at any step; the
release never asleep (and never preempted in this run); every READ by
RPC released in place, none on nfsiod; and, with readers killed with
RPCs in flight, no last put of an open context under an RPC worker,
those that were last handed to nfsiod (`nfs_free_open_context_work`).
NFSv4.2 not run here (nfsd serves NFSv3 alone; it has its own run,
below).  The control, step 2's test build releasing the context in
place too, put 131 last ones under an RPC worker in the same sequence:
the probe sees the hazard, and the commit removes it.

| arm | READs | where completed | released in place | last context puts |
|---|---|---|---|---|
| R-rpc, readers killed 80 times | 302730 | RPC worker 302557, submitter 173 | 302730 | a task 185, nfsiod 135 |
| R-localio-N, readers killed 80 times | 493482 | LOCALIO 289406, RPC worker 203915, submitter 161 | 204076 | a task 191, nfsiod 129 |
| R-localio-Y, readers killed 80 times | 642851 | LOCALIO 642851 | 0 | a task 320 |
| T-control, readers killed 80 times | 290223 | RPC worker 290064, submitter 159 | 0 | UNDER AN RPC WORKER 131, a task 189 |
| R-rpc 4k, four engines (verify exit 0) | 131072 | RPC worker 131069, submitter 3 | 131072 | - |
| R-rpc 256k, four engines (verify exit 0) | 16384 | RPC worker 16384 | 16384 | - |
| R-rpc 1m, four engines (verify exit 0) | 32768 | RPC worker 32767, submitter 1 | 32768 | - |
| R-localio-N 4k, four engines (verify exit 0) | 131072 | LOCALIO 131072 | 0 | - |
| R-localio-N 256k, four engines (verify exit 0) | 16384 | LOCALIO 8128, RPC worker 8256 | 8256 | - |
| R-localio-N 1m, four engines (verify exit 0) | 32768 | RPC worker 32766, submitter 2 | 32768 | - |
| R-localio-Y 4k, four engines (verify exit 0) | 131072 | LOCALIO 131072 | 0 | - |
| R-localio-Y 256k, four engines (verify exit 0) | 16384 | LOCALIO 16384 | 0 | - |
| R-localio-Y 1m, four engines (verify exit 0) | 32768 | LOCALIO 32768 | 0 | - |

### The rate: the final build against H259's (18:43 to 18:49)

[`ab264r.sh`](ab264r.sh), log `/var/tmp/zc-run-logs/ab264r.log`, step
2's geometry (eight mounts at 127.0.0.23x, NFSv3, nconnect 4, LOCALIO
off, fio 16 jobs on CPUs 0-7 and 56-63, 4 KiB random READs on io_uring
with registered buffers, iodepth 64), each arm its own load and mounts.
Counted first: rpciod 1.89 a READ on both, nfsiod's release 0.89 on
H259 (nfs 1CE3) and 0.00 on the commit (nfs C961).  Then P R R P R P P
R, unprobed:

| arm | runs, M IOPS | mean | k cycles a READ, whole host | host busy |
|---|---|---|---|---|
| P, H259 | 1.573, 1.578, 1.596, 1.601 | 1.587 | 64.02, 64.44, 64.41, 64.35 (64.31) | 75.3 to 77.1% (76.4) |
| R, the commit | 1.572, 1.581, 1.612, 1.618 | 1.596 | 58.57, 58.77, 59.78, 59.43 (59.14) | 69.1 to 71.3% (70.2) |

**8.0% fewer cycles a READ over the whole host** (client and server
together, so the client's own share is larger), 4.7 to 5.9 k in every
pair, as step 2's test build (8.9%); **IOPS level** (+0.6%, inside the
drift over the run, both arms rising), since fio's CPUs are full on
both: the saving shows as the host 6 points less busy.  No fio error,
no new kernel warning, the setting at rest after it.  On 106 the client
has its own CPUs, so what this buys there is for a run there to show.

### The commit folded (18:57)

Mike: "fold 44253fd35898c into 36cec58f5e8ea and the header for
36cec58f5e8ea is quite long, try to improve it without making it
confusing".  The two are one commit, `588beb43ebe51` ("NFS: Complete an
O_DIRECT READ without a trip to nfsiod"), whose message is half the
length: what the trip costs, why nfsiod holds the release (the three
commits), why an O_DIRECT READ sent with the generic call ops needs
none of it but the open context, what the change does, and what keeps
nfsiod.  The tree is the same as before the fold (checked with `git
diff`), and the commit's change is exactly the two's.  The tip before
it is kept as `kernel-7.3/canary.pre-fold-264`.  The build tested
(`nfs-264-R2`, nfs C961) is this commit's source: everything above
measured on C961 stands for it.

### NFSv4.2 (19:00 to 19:04): PASS

Mike: "yes, enable NFSv4.2 for one loopback run and put it back".
[`v42-264.sh`](v42-264.sh), log `/var/tmp/zc-run-logs/v42-264.log`:
the v3-only drop-in moved aside and nfs-server restarted (nfsd +4.1
+4.2, 512 threads, nfsdcld still masked), `settled.sh apply` with
`EXP_NFSD_V4=on` to place nfsd's threads again, 95 s for the grace
period, `ONLY=v42 check264.sh`, then `settled.sh apply` with the drop-in
back: nfsd NFSv3 alone and the audit the settled setting at 19:03:57.
Four attempts before it stopped on the harness, each putting the
setting back: `nfsv4.ko` needs `nfsidmap.ko` first; the check's own
audit refused v4 (now `EXP_NFSD_V4`); the restart left nfsd's threads
on every CPU (now placed again by `apply`); and nfs-utils 3.1.1's
`exportfs` exits 1 with v4 on though the export is made (reproduced by
hand; the export now counts when `exportfs -v` lists it).

On nfs C961, NFSv4.2, LOCALIO off: 256 KiB and 1 MiB written and read
back verified on io_uring with registered buffers, io_uring, libaio
and psync, 24,576 READs, every one released in place (all on an RPC
worker but 7 in the submitter), none on nfsiod, never asleep.  Readers
killed with RPCs in flight, 80 times: 298,224 READs released in place,
never asleep; no last put of an open context under an RPC worker, and
the 140 that were last went to nfsiod, each doing its NFSv4 CLOSE
there (the 140 `rpc_async_release` counted are those CLOSEs' own
tasks, released on nfsiod as before).  No new kernel warning; the
umount 0.1 s.

## Where round 264 stands

**The commit, `588beb43ebe51` ("NFS: Complete an O_DIRECT READ without
a trip to nfsiod"), is done as far as tardis2 alone can take it:**

- Audited by 36 workers (Fable and Opus), the hazards found (the last
  open-context put, pNFS resends, the WRITE's `commit_mutex`) designed
  out, the exclusion Mike questioned dropped, folded and reworded.
- Checked on loopback, NFSv3 with LOCALIO off and on (request batching
  N and Y) and NFSv4.2: every read verified on four engines, the
  release never asleep, no last context put on an RPC worker while the
  control showed 131, no new kernel warning, the routes counted so that
  LOCALIO's passes are not passes of nothing.
- Measured on loopback against H259's build: the nfsiod trip gone, 8.0%
  fewer cycles a READ over the whole host, IOPS level with fio's CPUs
  full.

**Owed, all on 106 (lent out today):** the change in a client stack
(`cbuild136.sh` from H259's tree with the commit), IOPS against H259 on
the real geometry, and the WRITE (77.6) and READ (81.0) passes with the
client on it, as every round that changes the client's path owes;
installing it in the client's `updates/` is Mike's to say after those.
Open, outside the commit: flexfiles' data server READs
(FUTURE-SUBPROJECTS.md, "A flexfiles data server READ's release,
split"), the in-kernel iocb completions on rpciod, `exit_nfs_fs()`'s
`synchronize_rcu_tasks()` only under LOCALIO, swap-in's
`RPC_TASK_INLINE_OK`.

## On 106 (3 December, 21:00): the client stack and the passes

Mike: "the 106 client is available again, we can test the nfs client
changes completely with READ and WRITE and IOPS passes that haven't
happened since I let a coworker borrow the 106 client".  106 came back
on 559 with H259 in its `updates/` and `zc-nfs.conf` as left; the audit,
the client's included, the settled setting.

**The stack, H265:** `/root/zc-ckern/H265`, H259's tree (its `fs/nfs`
and `fs/nfs_common` checked the same as the branch's at
`313782f85c03b`; its `net/sunrpc` 559's, which differs from the branch
only in the server's `svc_xprt.c`) with the five files the branch has
changed since: `588beb43ebe51` (round 264) and `016ddafa7e7eb` (round
265).  Built with `cbuild136.sh`: nfs `9836D769B05FA5F3ED6705B` (the
source tardis2's `nfs-265-F` built, the same srcversion),
nfs_layout_flexfiles `05E252BAE88941423023F41`, sunrpc
`4CA9C7895BFF9DC6689D3E9` as H259's; 17 modules, the 8 compiler and
pahole notes every client build has.

**The plan, [`client264.sh`](client264.sh) from t2-r2206:** the trips
counted on H265 (nfsiod's release to 0 against step 1's 0.94 on H259);
IOPS B N N B N B B N (H259, H265); then with the client on H265 the
WRITE pass (77.6) and the READ pass (81.0), each run again on RERUN.
The client is left on H259 after, its `updates/` unchanged until Mike
says otherwise.

### On 106: the results (21:04 to 21:40)

Log `/var/tmp/zc-run-logs/client264.log`.

**The trips on H265 (t2-r2206, probed, 4.55 M IOPS):** nfsiod's
release **0.000 a READ** against step 1's 0.94 on H259 (t2-r2205,
probed, 4.07 M).  (rpciod 1.66 a READ call here, counted against the
client's NFSv3 READ calls, where step 1 counted against RPC tasks.)

**IOPS, B N N B N B B N, unprobed:**

| arm | runs | M IOPS | mean | client busy |
|---|---|---|---|---|
| B, H259 | t2-r2207, r2210, r2212, r2213 | 4.57, 4.51, 4.63, 4.54 | 4.56 | 90 to 91% |
| N, H265 | t2-r2208, r2209, r2211, r2214 | 4.65, 4.73, 4.62, 4.63 | **4.66** | 88 to 89% |

**+2.1%**, H265 ahead in three pairs and level in the fourth (4.62
against 4.63), the client 2 points less busy; every H265 run above 4.6,
and t2-r2209's **4.73 M the best IOPS run on record** (round 243's 4.66
before it).  H259 itself read 4.51 to 4.63, against this morning's 4.37
to 4.50 on the same stack: 106 was rebooted while lent out, so the step
round 264 could not explain may have been the client's state.

**The WRITE pass on H265: t2-r2215, PASS, 78.90 GB/s**, no drive
stepped down, no new kernel warning.

**The READ pass on H265: t2-r2216, FAIL, 76.06 GB/s**, no new kernel
warning.  The drives were the limit: all eight read 9.6 to 9.7 GB/s at
98% busy, where every good pass had them at 10.4 to 10.6 (t2-r2189
84.32, r2181 83.00, r2156 81.83); the client 48% busy, the server's
CPUs 15 to 18%, both ports even, no drops.  It ran about 3 minutes
after the WRITE pass had written some 159 GB to each drive (t2-r2189
ran 20 minutes after its WRITE passes).  So the drives look slowed by
the writes, not the client, but a pass below 80 is not explained away:
the READ passes are run again, H259 and H265 interleaved (B N N B), so
that a stack would show beside the other and the drives' recovery shows
in both.

### The READ passes again (21:42 to 21:56)

[`readab264.sh`](readab264.sh), log `/var/tmp/zc-run-logs/readab264.log`:

| run | client | GB/s | each drive, GB/s | client busy |
|---|---|---|---|---|
| t2-r2216 | H265 | 76.06 FAIL | 9.6 to 9.7 | 48% |
| t2-r2217 | H259 | 77.98 FAIL | 9.7 to 10.0 | 50% |
| t2-r2218 | H265 | 78.37 FAIL | 9.8 to 9.9 | 48% |
| t2-r2219 | H265, the drives trimmed first | 79.26 FAIL | 9.7 to 10.2 | 49% |

**H259 fails as H265 does: the READ passes are the drives', not the
client stack's.**  Every pass is drive-bound (each drive 98 to 99% busy
at under 10.2 GB/s, where every good pass had 10.4 to 10.6), the client
under half busy, and the two stacks read the same in turns, rising
slowly together as the drives recover from t2-r2215's writes.

- Mike stopped the A/B ("stop the current A/B") after t2-r2218 had
  started; its run was interrupted (twoport.sh's EXIT trap) as it was
  finishing, so it has its result, and its clean-up and read-check.sh's
  apply left the setting at rest.  Mike: "well we need to cleanly
  stop.. don't create problems needlessly": a run is stopped between
  passes, not inside one.
- **t2-r2219, Mike's "ok, do a TRIM run"**, a one-off against "No
  trims" on his word (`trim264.sh`: read-check.sh `TRIM=1`, the eight
  drives fstrimmed, 120 s, the pass): 79.26 GB/s, no better than the
  untrimmed passes beside it.

The client stack is left on H259 (its `updates/`), the audit the
settled setting.

### The READ A/B after 30 minutes' rest (22:42 to 23:01)

Mike: "let the drives rest 30 min then run the READ A/B".  Nothing ran
22:11 to 22:42; then readab264.sh, B N N B (log
`/var/tmp/zc-run-logs/readab264.log`):

| run | client | GB/s | port a drives | port b drives | completion ms a / b |
|---|---|---|---|---|---|
| t2-r2220 | H259 | 80.26 RERUN | 9.9 to 10.0 | 10.2 to 10.3 | 6.79 / 6.59 |
| t2-r2221 | H265 | 77.27 FAIL | 9.5 | 10.2 to 10.3 | 7.14 / 6.76 |
| t2-r2222 | H265 | 78.06 FAIL | 9.9 | 9.8 to 9.9 | 6.81 / 6.94 |
| t2-r2223 | H259 | 79.81 FAIL | 10.4 to 10.5 | 9.6 | |

H259 80.04 on average, H265 77.67: **H265 about 3% lower**, and over
every pass since t2-r2215 (the trimmed one aside) H259 79.35 (three)
and H265 77.44 (three).  No new kernel warning.

**This undoes what was said above, that the READ passes are the
drives' and not the stack's.**  The drives read near 100% busy in every
pass, but an NVMe drive reads near 100% busy with any I/O outstanding,
so that does not show they set the rate: fewer READs in flight from the
client would read the same way.  Not yet measured, but what would fit:
the worker that handles a reply now runs its READ's completion before
it takes the next reply on that connection, where nfsiod took it on
another CPU; at 4 KiB, the client CPU-bound, the trip saved wins
(IOPS +2.1%), and in the READ pass (fio reading 1 MiB at a time, each
split by the client's rsize into four 256 KiB READs, on 32 connections)
the time added to each reply's handling may cost more.  Though what is
added there is small: of a 1 MiB I/O's four releases, three only drop
their header's and request's references (a registered buffer's pages
are neither dirtied nor unpinned since round 258), and the fourth
completes the I/O to io_uring too; so this is to be measured before it
is believed.  The flexfiles run on loopback (round
265: one connection, bound by latency, IOPS 4% lower) points the same
way.

**H265 is not installed; 106 stays on H259.**  The READ pass is a
regression until shown otherwise.

### After 3 hours' rest: the H259 pass and the profiled A/B (02:30 to 02:57)

`restab264.sh` (Mike: "let the drives rest 2 hours, then run H259
READ pass and then the A/B", then "switch A/B so it starts with
H265"): the drives idle from 23:21, then a READ pass on H259, then
`prof-read.sh` passes N B B N.  Its first start held its 2 hours in
`REST`, which `read-check.sh` and `twoport.sh` read for their own rest,
so t2-r2224 slept 2 hours more from 01:21; stopped in that sleep (no
mount made) and run again at 02:30 with the chain's rest renamed
`RESTAB` (`99d2d0379956d`).  So the drives rested 3 h 10 min.

| run | stack | GB/s | drives a / b | client busy | client us a READ | kworker | idle CPUs' irqs |
|---|---|---|---|---|---|---|---|
| t2-r2224 | B H259 (read-check) | 78.70 FAIL | 9.7-9.8 / 10.0-10.1 | 50% | | | |
| t2-r2225 | N H265 | 78.60 | 9.9-10.0 / 9.4-9.5 | 48% | 81.57 | 61.79 | 10.31 |
| t2-r2226 | B H259 | 81.61 | 10.0-10.2 / 10.3-10.4 | 53% | 84.95 | 66.81 | 8.28 |
| t2-r2227 | B H259 | 77.13 | 9.3 / 9.8-9.9 | 49% | 84.19 | 63.54 | 10.95 |
| t2-r2228 | N H265 | 77.87 | 9.5-9.6 / 10.0-10.1 | 49% | 82.55 | 62.49 | 10.51 |

(Client us a READ at 3.6 GHz from counted cycles, a "READ" being one
256 KiB READ; fio 1.54 to 1.77 and other 7.94 to 8.08 in each.)

- **Rest does not bring H259's READ pass back.**  After 3 hours it
  read 78.70, then 81.61 and 77.13: H259 alone spans 77.13 to 81.61
  in 25 minutes, on drives reading 9.3 to 10.4 GB/s each, against
  84.32 this morning (t2-r2189).  The rate moves with the drives, by
  pass, on either stack.
- **H265 against H259 in the rate: 78.24 against 79.37 (mean of two
  each), inside H259's own spread of 4.5 GB/s.**  Not a regression
  this A/B can show; nor a gain.
- **H265 costs the client less a READ: 81.57 and 82.55 us against
  84.95 and 84.19, 2.5 us (3.0%) fewer**, nearly all in the kworkers
  (62.1 against 65.2 us): the nfsiod trip gone, as the trip count
  (0.000 a READ) and IOPS (+2.1%) said.  The hypothesis above, that
  the release in place slows the worker's next reply enough to cost
  the rate, finds nothing here: the client is 48 to 53% busy either
  way and the in-place release costs less in total.

The client is left on H259 (`settled.sh audit rest`: the settled
setting).  Whether H265 goes into 106's `updates/` is Mike's.

### H265 installed; the READ pass is not the client's (03:00 to 03:30)

Mike, 4 December: "yes, install H265 in the client's updates/ but this
READ pass regression cannot stand".  H265 is in 106's `updates/` (nfs
9836, sunrpc 4CA9; H259 kept in `/root/zc-ckern/updates-H259/`;
`4747fc1397a48`).

Where the READ pass's shortfall is, checked after t2-r2228 (77.87):

- **Not the server's state after the loopback day:** nfsd is 558's own
  (1549), sunrpc FEAD from `updates/`, xeu 472A, no NFS client module
  loaded on tardis2, `settled.sh` the settled setting, and t2-r2224's
  `apply.txt` identical to t2-r2189's (84.32).
- **Not the drives:** `contrast.sh fio` (round 218's local read, 1 MiB,
  16 deep a drive), `contrast-264a`: **104.67 GB/s, 13.03 to 13.11 a
  drive**, as on 17 November (104.58) and 30 November (104.71).
- **Not the files the pass reads, nor how they were written:** tonight's
  passes read the files t2-r2216 filled fresh (t2-r2215's WRITE pass
  found no valid marker after the IOPS runs and deleted them), where
  this morning's 84.32 read files a WRITE pass had overwritten in place.
  Those same files (`f-a.*`, `f-b.*`) read locally at the pass's 256 KiB,
  16 deep a drive ([files264.fio](files264.fio)): **102.52 GB/s, 12.75
  to 12.87 a drive.**  (The 25G against 17G in `geometry.txt` is `du`
  counting other files; the fill job is byte for byte the same.)
- **Not the client stack:** H259 alone read 77.13 to 81.61 tonight.

These checks rule out a fault in the drives or the files; they do not
say the NFS path holds the drives back.  A drive reads 12.8 GB/s alone
because nothing else is moving; in the pass, the NVMe DMA and the
network's run at once, and the CPU mesh is congested (Mike, 4 December:
"Its the combination of NVMe and network all being pushed at the same
time, and the cpu mesh having congestion").  Round 104's frame: the
drives alone 104.58, the ports alone 98.31 with iperf3, both at once
with no NFS between about 116 GB/s of DMA; the pass carries about 160.
The pass moves from pass to pass with that congestion (round 256's
conclusion), on either client stack.

### The passes on H265 from `updates/` (4 December)

Mike: "run the READ, WRITE and IOPS passes on H265 from updates/".
[passes264.sh](passes264.sh) from t2-r2229: the READ pass, the WRITE
pass (each once more on RERUN), then IOPS twice, with the client on
H265 as `modprobe` loads it.  Marks: READ 81.0, WRITE 77.6; IOPS
against H265's 4.66 M and H259's 4.56 M in the A/B above.

| run | pass | result | drives a / b, GB/s each | client busy |
|---|---|---|---|---|
| t2-r2229 | READ | 80.94, RERUN | 9.8 / 10.4-10.5 | 51% |
| t2-r2230 | READ | 80.78, RERUN | 9.9-10.0 / 10.2-10.3 | 52% |
| t2-r2231 | WRITE | **78.90, PASS**, no drive stepped down | writing 9.9 / 9.8-9.9 | 29% |
| t2-r2232 | IOPS | **4.67 M** (2.33 / 2.34), p99 2.74 / 2.70 ms | | 89% |
| t2-r2233 | IOPS | **4.51 M** (2.24 / 2.27), p99 2.87 / 2.90 ms | | 87% |

No new kernel warning in any.  **WRITE passes; IOPS 4.67 and 4.51 M,
mean 4.59, as in the A/B (H265 4.66, H259 4.56).  READ 80.94 and
80.78: below 81.0 twice, which the READ rule counts as a regression
unless Mike decides**, both within 0.22 GB/s of the mark and above the
10 passes of 3 and 4 December on either stack (76.06 to 81.61; H259's
own 77.13 to 81.61), the pass's spread being the mesh's (above).

**t2-r2234, READ once more on H265 (Mike: "run the READ pass once more
on H265"): 79.52 GB/s, FAIL**, drives a 9.4 to 9.5, b 10.4 to 10.6 GB/s
each, client 50% busy, no new kernel warning.  H265's READ passes from
`updates/`: 80.94, 80.78, 79.52.

**t2-r2235, READ once more on H259 (Mike: "run the READ pass on H259
once more"), 16:00: PASS, 83.69 GB/s**, drives a 10.3 to 10.5, b 10.5
to 10.6 GB/s each, client 54% busy, no new kernel warning.  The client
swapped to `/root/zc-ckern/H259/root/` for it (nfs 1CE3) and back to
H265 from `updates/` after; the server as at t2-r2189 (sunrpc FEAD,
nfsd 1549, xeu 472A; H259 and H265 are client stacks only).  H265's
three passes from `updates/` today: 80.94, 80.78, 79.52.

### The interleaved READ A/B, H265 first (4 December)

Mike: "run the interleaved READ A/B, H265 first".
[readab264b.sh](readab264b.sh) from t2-r2236: eight READ passes back to
back, N B N B N B N B (N: H265 from `updates/`; B: H259 from
`/root/zc-ckern/H259/root/`), each pass's rate, drives and client load.
What decides it: whether H265's passes sit below H259's pass for pass,
across the mesh's spread.  The client is left on H265.

Stopped after two passes (Mike: "stop after the t2-r2237 test
(H259)"; the loop stopped during t2-r2237, which ran to its end):

| run | stack | GB/s | drives a / b, GB/s each | client busy |
|---|---|---|---|---|
| t2-r2236 | N H265 | 80.87 RERUN | 9.9 / 10.4-10.5 | 52% |
| t2-r2237 | B H259 | 79.06 FAIL | 9.9-10.0 / 10.0 | 52% |

No new kernel warning.  H259 read 79.06 ten minutes after its 83.69
(t2-r2235), below H265's 80.87 beside it.  The client back on H265
from `updates/`; `settled.sh audit rest`: the settled setting.

### One more READ pass on H265 before tardis2's reboot (5 December)

Mike, 5 December: "nvme7 was reused for a different test framework.
please re-run READ pass using H265 before I reboot shortly".  The
drives had been unmounted and nfs-server stopped the day before;
nvme7 now holds that framework's files at its root (8.1 GB of `f.*`,
left alone: the pass writes only `zcbudget/`), and no `zcbudget/` of
its own, so the pass refilled every drive.  The eight drives mounted
again (`noatime,lazytime`), nfs-server started, both ports pinged,
`settled.sh apply` ended in the settled setting; the client on H265
from its `updates/` (nfs 9836).

- **t2-r2238, H265: 81.68 GB/s, PASS**, no new kernel warning, no
  drive stepped down; port a's drives 9.6 to 9.7 GB/s each, port b's
  10.6 to 10.7, the busiest 99 and 100% busy.
- **t2-r2239, H265 again (Mike: "run the READ pass again"): 80.83
  GB/s, RERUN**, no new kernel warning, no drive stepped down; port a's
  drives 9.4 to 9.5 GB/s each, port b's 10.7 to 10.8, the busiest 98
  and 100% busy.  Port a's drives gave up 0.2 GB/s each against
  t2-r2238, port b's held.
- **t2-r2240, H265 once more (Mike: "run the READ pass once more"):
  79.05 GB/s, FAIL**, no new kernel warning, no drive stepped down;
  port a's drives 9.7 to 9.8 GB/s each, port b's 10.0 to 10.1, the
  busiest 98 and 99% busy.  This time port a's drives gained and port
  b's gave up 0.7 GB/s each.

The three passes ran back to back, five minutes apart, with nothing
changed: 81.68, 80.83, 79.05.  Each lower than the one before, as
H259's 83.69 then 79.06 (t2-r2235, r2237), and the loss moved from one
port's drives to the other's between passes.

Beside round 264's passes on H265 (77.87 to 80.94, t2-r2225 to
r2236) and H259's (77.13 to 83.69), it is in the same spread: the mesh
carrying NVMe and network DMA at once, not the client's stack, decides
where a pass lands.

### The READ pass after tardis2's reboot into build 564 (5 December)

Mike, 5 December: "system is back up after reboot, see if ports are
up, and if so do full bringup and a READ pass".  tardis2 came up on
build 564 (`7.3.7-20.hs.564.canary.el10.aarch64+16k`), its own
sunrpc (`1C5FB3C91D182CDB1D122B9`) and nfsd, nothing in `updates/`,
xeu 472A from kmod-xsight.  Its source is the tree through
`94fa98495a538` (Mike: "all of 564's changes are reflected in the tree
through commit 94fa98495a538"), which carries FEAD's prefetch
(`5b5f5b991513`), A70F's discard-mark skip (`22b9e7f87e9b`) and the rtc
pool's floor (`089ff2626632`), so 564's own sunrpc is the stack 558
ran from `updates/`; beyond it, the xfs IOCB_NOSERIAL commits
(`a61a8d24aac0`, `6cde00265b7c`, the A/B knob `noserial_mode`, at its
default 2, range) and `30055414a5b4` (nfs_common: a direct write's
middle on block boundaries).  Both ports pinged; `bringup.sh 32768 256`
armed kdump (1 GiB) and mounted the eight drives; `settled.sh apply`
ended in the settled setting; `fstrim.timer` disabled.  The client
stays on build 559 with H265 from its `updates/` (nfs 9836).

- **t2-r2241, build 564 with H265: 82.33 GB/s, PASS**, no new kernel
  warning, no drive stepped down; port a 42.20 GB/s, its drives 10.5 to
  10.7 GB/s each; port b 40.13, its drives 10.1 to 10.2; the busiest
  100% busy on both.
- **t2-r2242, WRITE pass on build 564 with H265 (Mike: "yes, run the
  WRITE pass"), for 564's xfs and nfs_common changes to the write path:
  78.97 GB/s, PASS**, no new kernel warning, no drive stepped down;
  port a 39.47 GB/s and port b 39.50 (wire 39.85 and 39.87), the
  drives 9.8 to 9.9 GB/s each, the busiest 99% busy; ring drops 61 and
  68, as build 558's passes (t2-r2186 to r2188: 56 to 84).  Beside 558
  with FEAD from `updates/` (t2-r2186 to r2188, 78.75 to 78.98; H265's
  t2-r2215 and r2231, 78.90 each), the same.
- **t2-r2243, build 564 with H265 again (Mike: "run the READ pass
  again"), after the WRITE pass: 81.73 GB/s, PASS**, no new kernel
  warning, no drive stepped down; port a 40.32 GB/s, its drives 10.1 to
  10.2 GB/s each; port b 41.41, its drives 10.3 to 10.4; the busiest
  100% busy on both.  0.6 GB/s below t2-r2241, the loss on port a's
  drives this time (port b's gained 0.2 each); on 558 the second pass
  of three had fallen 0.85 (t2-r2238, r2239).
- **After a power reset (5 December, 15:46), build 564 again with
  H265: both ports answered 3 of 3 both ways before `bringup.sh`.  The
  boot numbered the NVMe drives differently: the Micron root drive is
  now `nvme7n1` (`nvme8n1` before) and the eighth data drive
  `nvme8n1`, so `bringup.sh 32768 256` left `/hs/nvme7` unmounted and
  the first READ pass, t2-r2244, stopped before fio on "/hs/nvme7 is
  not mounted".  Its end audit's two BAD client items (workqueue scope
  numa, irqbalance inactive) were read before twoport.sh had put the
  client back; the client was at rest ten seconds later.  With
  `nvme8n1` (the only unmounted data XFS, holding `zcbudget` as the
  others) mounted `noatime,lazytime` at `/hs/nvme7` and `settled.sh
  apply` ending in "the settled setting":**
- **t2-r2245, build 564 with H265 after the reset: 81.38 GB/s, PASS**,
  no new kernel warning, no drive stepped down; port a 38.70 GB/s, its
  drives 9.4 to 9.5 GB/s each; port b 42.68, its drives 10.6 to 10.8;
  the busiest 98% and 100% busy.  Beside t2-r2241 and r2243 (82.33,
  81.73), the same within the run-to-run spread.
- **Correction (Mike: "in previous runs it was nvme7"): t2-r2245 ran
  with `/hs/nvme6` and `/hs/nvme7` swapped.**  The reset renumbered
  three drives, not two: the Micron became `nvme7n1`, `/hs/nvme6`'s
  drive (serial RS6U68B25600669Q, XFS `982a77ca`) `nvme8n1`, and
  `/hs/nvme7`'s (RS6U68B25600665W, the drive the other test framework
  also uses; its last XFS of 76 on 5 December, `4e2322dd`, made at
  05:43 and holding its 8.1 GB `f`) `nvme6n1`.  `bringup.sh` mounted
  `nvme6n1` on `/hs/nvme6`, and the drive "only unmounted" above was
  `/hs/nvme6`'s, mounted on `/hs/nvme7`.  Both are port b's, so
  t2-r2245 read the same four drives a port, and its figure stands;
  t2-r2244 and r2245 left a 4.1 GB `zcbudget/` beside the framework's
  `f` on 665W (`f` left alone).  With nfs-server stopped and no NFS
  connection, the two were mounted again as in every boot before the
  reset (669Q on `/hs/nvme6`, 665W on `/hs/nvme7`), and `settled.sh
  apply` ended in the settled setting.  `common.sh` now finds each
  data drive by its serial (`5ef4b0faf003`; Mike: the passes keep
  using 665W), not by filesystem UUID, which the framework changes.
- **t2-r2246, build 564 with H265, `/hs/nvme6` and `/hs/nvme7` on
  their own drives again (Mike: "run the READ pass again"): 78.72
  GB/s, FAIL**, no new kernel warning, no drive stepped down; port a
  38.69 GB/s, its drives 9.6 to 9.7 GB/s each; port b 40.03, its drives
  10.0 to 10.2 (against 10.6 to 10.8 in t2-r2245); the busiest 98 and
  99% busy, rings 25%, no ring or FIFO drops.  Nothing in the kernel,
  sunrpc, client or setting changed since t2-r2245 (81.38): port b's
  drives gave up 0.6 GB/s each, as in the falls of back-to-back passes
  before the reset (81.68, 80.83, 79.05, t2-r2238 to r2240).
