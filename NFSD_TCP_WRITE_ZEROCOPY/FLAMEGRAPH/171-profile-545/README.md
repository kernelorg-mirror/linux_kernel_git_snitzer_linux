# Round 171: the server and the client profiled on build 545

Mike, 20 November: "profile the client and server to see what next
round should be", "using IOPS method".

Round 170 put both hosts on build 545 (server on its own modules,
client with the tip's 17 in `updates/`): 3.47 M IOPS at 14.20 µs of
the server's CPU and 10.65 µs of the client's a READ (`t2-r1282`).
This round profiles that setting, as rounds 160, 161 and 165 did:

- `t2-r1283`: the server, round 165's `profile-net.sh` (round 160's
  stage table, then the network by path);
- `t2-r1284`: the client, round 161's `profile-client.sh`.

Each is one `settled-iops.sh` run of `nfs4k.sh` at iodepth 96, with
8 s of `perf record -a -g` at 999 Hz from the load's eighth second.
They run one after the other (`profile-both.sh`), so that neither
host's perf is in the other's figure.

## The runs (20 November, 18:07 to 18:16)

| Run | Profiled | IOPS | a / b M | p99 ms a / b | Server busy | Client busy | µs a READ (mpstat) |
|---|---|---|---|---|---|---|---|
| `t2-r1283` | server | 3.24 M | 1.64 / 1.60 | 3.29 / 3.46 | 78% (100%) | 74% (98%) | server 15.41 |
| `t2-r1284` | client | 3.38 M | 1.70 / 1.68 | 3.29 / 3.29 | 78% (100%) | 77% (99%) | client 10.93 |

No new kernel warning; the audit after each reads the settled
setting.  `t2-r1283` is one of the server's slow runs (as `t2-r1278`,
3.30 M at 14.74 µs): its samples total 18.63 µs a READ, scaled below
by 15.41 / 18.63 as round 167 scaled its own.

## The server, µs a READ (scaled)

| stage | `t2-r1272` (167, 541) | `t2-r1283` (545) | change |
|---|---|---|---|
| TCP/IP send | 1.82 | 2.04 | +0.22 |
| sunrpc (rtc, dispatch) | 1.62 | 1.61 | 0 |
| nfsd READ and XDR | 1.47 | 1.60 | +0.13 |
| TCP/IP receive | 1.38 | 1.45 | +0.07 |
| RPC receive (socket) | 1.27 | 1.42 | +0.15 |
| softirq (other) | 1.21 | 1.27 | +0.06 |
| skb and page free | 1.04 | 1.10 | +0.06 |
| XFS | 1.04 | 1.09 | +0.05 |
| NIC driver (xeu) | 0.98 | 1.08 | +0.10 |
| block, NVMe, iomap | 0.86 | 0.96 | +0.10 |
| auth and creds | 0.53 | 0.56 | +0.03 |
| fh_verify, export, DRC | 0.53 | 0.51 | -0.02 |
| TCP ACK, workqueue, RPC send, other | 0.68 | 0.72 | +0.04 |
| **all** | **14.44** | **15.41** | **+0.97** |

- Nearly every stage is 5 to 10% up, none by much: a slow run of the
  same costs, not a new cost.  XFS's inode GC is back (0.27 µs, the
  passes' files freed in the background, in XFS above).
- The network is 8.05 µs (52%), as in round 167: `process_backlog` on
  nfsd's CPUs 2.27, the reply's `tcp_sendmsg` 1.65, softirq other
  1.39, TX completion 0.91, the socket read 0.84, `xeu_rx_poll` 0.75.

**Leaves outside the network worth a look (raw µs a READ):**

| leaf | callers | µs |
|---|---|---|
| `down_read_trylock` + `__up_read` | `xfs_ilock_nowait` (the inode's shared lock, every READ) | 0.48 |
| `percpu_counter_add_batch` | `nfsd_finish_read` 0.15, `svc_xprt_recv_call` 0.10, `nfsd_cache_lookup` 0.05, rtc 0.09 | 0.39 |
| `arch_counter_get_cntpct` | `ktime_get` from TCP, `svc_xprt_recv_call`, and block's I/O accounting (`blk_account_io_start` 0.07, `blk_mq_start_request` 0.07) | 0.31 |
| `_raw_spin_lock` | the qdisc 0.15, `xfs_read_iomap_begin` 0.12, `svc_rtc_fast` 0.10 | 0.43 |

## The client, µs a READ

| group | `t2-r1232` (161, 541's stack) | `t2-r1284` (545) | change |
|---|---|---|---|
| sunrpc client | 3.64 | 2.95 | -0.69 |
| network | 3.69 | 3.61 | -0.08 |
| scheduler and workqueue | 1.71 | 1.93 | +0.22 |
| NFS client | 1.49 | 1.38 | -0.11 |
| fio's own side | 1.10 | 1.12 | +0.02 |
| **all (samples)** | **11.67** | **11.07** | **-0.60** |

- Rounds 163 and 164 (the idle timer, the XID table) and 149's
  round-robin array show in sunrpc's 0.69 less.
- Spin locks are still 1.75 µs (16%): `xprt_alloc_slot`'s
  `reserve_lock` 0.21, `release_sock` 0.25, the qdisc 0.14,
  `rpc_count_iostats_metrics` 0.13 (0.02 of it contended),
  `try_to_wake_up` 0.10, `xprt_request_enqueue_receive` 0.10, and the
  workqueue pool's lock contended in `process_one_work` 0.07.
- Scheduler and workqueue are the one group to grow: rpciod's and
  xprtiod's wakeups and the pool lock, IOPS.md's limit.

## The per-CPU counters (Mike: "focus on nfsd's and sunrpc's per-CPU counters")

`percpu_counter_add_batch` is 0.30 µs a READ of `t2-r1283`'s samples
(raw, nfsd's CPUs; 0.25 scaled), by caller:

| caller | counter(s) | calls a READ | µs |
|---|---|---|---|
| `nfsd_finish_read` | `NFSD_STATS_IO_READ` (net), `EXP_STATS_IO_READ` and `EXP_STATS_IO_READ_STORAGE` (export), all `_add_local` | 3 | 0.112 |
| `svc_xprt_recv_call` | `sp_messages_arrived`, `percpu_counter_inc` (batch 128) | 1 | 0.077 |
| `nfsd_cache_lookup` | `NFSD_STATS_RC_NOCACHE`, `_add_local` | 1 | 0.039 |
| `svc_rtc_after_process`, `svc_rtc_unpark` | the rtc pool's `parked`, batch 64 | 2 | 0.068 |

- **The folds cost nothing:** samples under the fold's
  `raw_spin_lock_irqsave` are below 0.001 µs a READ.  The cost is the
  fast path, about 0.035 µs a call: on arm64 (`ARCH_HAVE_NMI_SAFE_CMPXCHG`)
  it is `this_cpu_read()` then `this_cpu_try_cmpxchg()`, two
  preempt-count round trips and an LSE `cas` that waits for its old
  value.  `perf annotate`: 19% of its samples after the `cas`, 27%
  after the two preempt-count checks.
- **`svc_xprt_recv_call`'s one call costs twice the others':** 13% of
  the function's samples stall on the load of `fbc->counters`.
  `sp_messages_arrived` is in `struct svc_pool`'s second line (offset
  88) with `sp_all_threads` and `sp_idle_threads`, an llist every
  idling thread pushes, and its own fold writes `lock` and `count`
  there every 128 calls a CPU.
- A plain per-CPU `u64` with `this_cpu_add()` is one preempt round
  trip and an LSE `stadd`, which does not wait.

**Not pursued (Mike, 20 November: "Not worth it").**  Mike asked
first what a conversion would grow, after per-operation per-CPU
conversions on the NFS client that cost more than they saved.  None
of these is allocated per operation, but the gain is small:

| counter | allocated | as per-CPU `u64` on 64 CPUs |
|---|---|---|
| `sp_messages_arrived` | once a pool | +216 B (296 to 512) |
| nfsd_net's `IO_READ`, `RC_NOCACHE` | once a net | +432 B |
| the export's `IO_READ`, `IO_READ_STORAGE` | once an export and client (`export_stats_get()`, shared across cache refreshes) | +432 B each, 3.4 KiB here, +43 MB at 1000 exports and 100 clients |

The net and sunrpc counters alone would save about 0.04 to 0.07 µs a
READ, with the export's 0.08 to 0.12, against a spread from run to
run of 14.1 to 14.7 µs.
