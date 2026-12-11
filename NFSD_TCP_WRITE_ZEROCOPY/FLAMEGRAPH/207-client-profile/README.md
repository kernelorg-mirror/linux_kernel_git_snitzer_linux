# Round 207: what limits IOPS on the client now

Mike, 27 November: "profile the client to see what limits IOPS now".
With RFS off (round 206) IOPS reads 4.34 to 4.46 M, mean 4.42, the
server's work CPUs 88 to 93% busy and the client 90 to 91%, its busiest
CPU 96 to 99%.  Round 161 profiled the client at 3.47 M (t2-r1232,
11.48 us of CPU a READ by mpstat): network 32%, the sunrpc client 31%,
scheduler and workqueue 15%, the NFS client 13%, fio's side 9%; by
command the kworkers (rpciod, xprtiod) 71%, fio 23%.

## Step 1

Round 161's own script, unchanged, at the settled setting:
`../161-client-cost/profile-client.sh 1776`: one settled-iops.sh run of
nfs4k.sh at iodepth 96, and from the load's eighth second 8 s of
`perf record -a -g` at 999 Hz on the client, its READs counted beside
it; `cstages.awk` charges each sample to a stage and groups by command.

## Step 1's result: the client's CPU a READ sets the level

t2-r1776, 27 November 20:05, the settled setting before and after, no
new kernel warning: 4.33 M IOPS (2.17 / 2.16 M) with the profile, the
client 90% busy (busiest 99%), the server 79% (busiest 96%).  34.60 M
READs in the 8 s sampled, **10.06 us of the client's CPU a READ**
(fio 2.55, kworkers 7.02, idle CPUs' interrupts 0.18, other 0.31),
against 10.63 in round 175's profile (t2-r1394, 22 November) and 11.67
in round 161's.

| stage | fio | kworker | all, us a READ | share | t2-r1394 |
|---|---|---|---|---|---|
| sunrpc client | 0.46 | 2.46 | **3.00** | 29.8% | 2.93 |
| NFS client | 0.83 | 0.67 | **1.53** | 15.2% | 1.43 |
| TCP/IP receive | 0.04 | 1.01 | 1.12 | 11.1% | 1.11 |
| TCP/IP send | 0.01 | 0.89 | 0.93 | 9.2% | 1.01 |
| scheduler, wakeups | 0.13 | 0.54 | 0.71 | 7.1% | 1.00 |
| NIC driver (mlx5) | 0.07 | 0.45 | 0.59 | 5.9% | 0.62 |
| workqueue | 0.04 | 0.52 | 0.59 | 5.8% | 0.73 |
| user space (fio, liburing) | 0.40 | 0.00 | 0.43 | 4.2% | 0.51 |
| io_uring | 0.30 | 0.04 | 0.34 | 3.4% | 0.38 |
| the rest (softirq, syscalls, frees, ACKs, IRQs) | | | 0.82 | 8.2% | 0.86 |

- **The client is CPU-bound, evenly**: its 48 CPUs are 87 to 99% busy
  (median 93%).  At 10.06 us a READ, 48 CPUs carry 4.77 M READs a
  second at 100%; at the 90.6% they run, 4.32 M, the run's 4.33.  So
  the level is the client's CPU a READ, not one CPU or one lock.
- **Contention is small**: the spin locks' slow path is 0.26 us a READ
  (2.6%), spread over the run queue's lock, the workqueue pool's, the
  transport's receive queue and the mount's iostats.  The uncontended
  locks are 0.95 us (`_raw_spin_lock`), 0.24 (`_bh`, all
  `release_sock`) and 0.15 (`_irqsave`): mostly the lines' moves
  between CPUs.
- **Against round 175** the READ costs 0.57 us less, nearly all in the
  wakeups (-0.29) and the workqueue (-0.14): at the higher rate the
  kworkers find more work a wakeup.

The hot spots, by round 174's table of the client's candidates:

| site | us a READ | before |
|---|---|---|
| `nfs_fattr_init` 0.233 and `nfs_pgheader_init` 0.181 on fio's CPU: a READ's attributes and header cleared | **0.41** | never a round (round 174: "next after" XFS's inode locks) |
| `release_sock` (`_raw_spin_lock_bh`), the socket's backlog | 0.24 | round 172 |
| nconnect's choice of transport: `xprt_switch_array_next_roundrobin` 0.129, `xprt_iter_get_next` 0.061, `xprt_iter_next_entry_roundrobin` 0.035 | 0.23 | round 146's array (kept), round 149 |
| `xprt_alloc_slot`'s `reserve_lock` | 0.22 | round 162: preallocated slots gained nothing |
| `sch_direct_xmit`: the client's qdisc lock | 0.11 | never on the client |
| `rpc_count_iostats_metrics`, the mount's per-procedure counters | 0.11 | round 138's per-CPU iostats, dropped (round 139) |
| `memcpy`: the reply's 4 KiB into fio's buffer | 0.34 | the one copy a READ must make |

No one site is above 4% of the READ: what would raise IOPS is a
number of these together, on the client (its NFS and sunrpc modules,
built into the client's `updates/` as before).

## What comes next (Mike, 27 November)

"save all of this as the focus of the round after testing the gitlab
kernel ...: so after testing tcp change in gitlab kernel, start the new
round on nfs_fattr_init and nfs_pgheader_init and then sch_direct_xmit".

1. **First, round 205's stage 1 on the gitlab kernel** built from
   `kernel-7.3/canary-WIP7` (`776d31d1dc937`): the plan in round 205's
   README, "Stage 1: after the boot into Mike's kernel from the tip".
2. **Then round 208, on the client**:
   - `nfs_fattr_init` (0.233 us a READ) and `nfs_pgheader_init`
     (0.181) on fio's CPU, a READ's attributes and its header cleared
     whole for each READ: 0.41 us, about 4% of the client's 10.06.
     What each READ needs cleared, and what can be left or cleared
     later, read before any code;
   - then `sch_direct_xmit` (0.11 us a READ), the client's qdisc lock
     on each transmit: never tried on the client (the qdisc rounds 07,
     31, 32 and 135 were the server's).
   The client's modules are built into its `updates/` as before
   (AGENTS.md's WRITE pass section has the stack in place), and each
   change takes the IOPS runs, then the WRITE and READ passes.
