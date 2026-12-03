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
