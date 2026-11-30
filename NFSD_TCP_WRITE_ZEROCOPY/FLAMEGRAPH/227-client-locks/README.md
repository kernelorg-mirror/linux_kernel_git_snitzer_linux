# FLAMEGRAPH round 227: the client's spin locks by caller

Mike, 30 November: "yes, start round 227 for the lock callers".  Round
226: the client's cost a READ is steady, 9.45 to 9.52 us (9.54 to 9.68
by the profile), and its largest leaf is the spin lock, 1.58 us a READ
(16%): `_raw_spin_lock` 0.95, `_raw_spin_lock_bh` 0.25,
`_raw_spin_lock_irqsave` 0.15 and `native_queued_spin_lock_slowpath`
0.23.  Round 226's stages charge a lock to its caller's stage and do
not name it.  Round 207 found the slow path spread over the run queue's
lock, the workqueue pool's, the transport's receive queue and the
mount's iostats.

## The run

[lock227.sh](lock227.sh): two settled-iops.sh runs of nfs4k.sh at
iodepth 96 as round 226's (`RUNTIME=35`, the server on sunrpc 7C99, the
client on build 554's own modules), each with 8 s from the load's
eighth second of `perf record -a -g` at 999 Hz on the client and its
READs counted.  [locks227.awk](locks227.awk) takes every sample whose
leaf is spin-lock code and charges it to the first frame up the chain
that is not (skipping `lock_sock_nested`, `__lock_sock` and the
`_raw_` and queued functions), with that frame's own caller beside it;
in us of the client's CPU a READ.

## Results (30 November, 04:46 to 04:54)

| run | IOPS | server us a READ | client us a READ | spin-lock leaves, us a READ |
|---|---|---|---|---|
| `t2-r1983` | 4.43 M | 10.98 | 9.53 | 1.865 (16.7% of all samples) |
| `t2-r1984` | 4.53 M | 10.88 | 9.54 | 1.841 (17.3%) |

No new kernel warning; the audit clean after.  The two runs agree to
0.01 or 0.02 us a READ in every caller.  By the lock taken (t2-r1983,
t2-r1984):

| lock | its callers, us a READ | in all |
|---|---|---|
| the transport's (`reserve_lock`, `queue_lock`, `transport_lock`) | `xprt_alloc_slot` <- `xprt_reserve` 0.206, 0.218; `xprt_request_enqueue_receive` <- `call_encode` 0.098, 0.102; `xprt_request_transmit` 0.051, 0.051; `xs_read_stream` 0.038, 0.038; `xprt_transmit`, `xprt_release`, `xprt_request_init`, `_enqueue_transmit`, `xprt_prepare_transmit`, `xprt_free_slot`, `rpc_wake_up_first_on_wq` 0.01 to 0.02 each | about 0.52 |
| the TCP socket's | `release_sock` 0.247, 0.246 (0.208 from `tcp_recvmsg`); `lock_sock` from `tcp_recvmsg` 0.085, 0.086 and from `tcp_sock_set_cork` 0.063, 0.062; `tcp_sendmsg`, `tcp_v4_rcv` 0.01 each | about 0.42 |
| workqueue, scheduler, timers | `try_to_wake_up` 0.082, 0.072; `process_one_work` 0.074, 0.062; the run queue 0.058, 0.051; `__queue_work` 0.048, 0.040; timers 0.057, 0.055; `complete` 0.029, 0.028; `pwq_dec_nr_in_flight` 0.017, 0.035 | about 0.37 |
| the client's per-procedure iostats (`om_lock`) | `rpc_count_iostats_metrics` <- `rpc_exit_task` 0.130, 0.123 (slow path 0.026) | 0.13 |
| the qdisc's root | `sch_direct_xmit` <- `__dev_xmit_skb` 0.121, 0.119 | 0.12 |
| the O_DIRECT request's (`dreq->lock`) | `nfs_direct_read_completion` 0.063, 0.062 | 0.06 |

## So

**This repeats round 211** (28 November, from round 210's profile),
which made the same table with the same figures: the socket's lock
0.20 us a READ, the slot table's `reserve_lock` 0.22, the transport's
queues 0.18, the NIC queue's 0.11, the iostats 0.11, the workqueue's
0.11.  It was not looked up before this round; the two figures
agreeing two days and a client build apart says only that nothing in
them moved.

Of the two callers this round pointed at, **both were tried**:

- **The iostats per CPU, round 138** (18 November, `772a7f50696af`):
  the lock gone, but the client's CPU a READ unchanged (11.73 against
  11.76 us), at about 72 bytes a procedure a CPU (76 KiB an NFSv3
  client on 48 CPUs against 2.8 KiB, NFSv4's table about three times
  longer).  Most of `rpc_count_iostats_metrics()`'s time is its first
  read of the task's `rpc_rqst` (`req->rq_ntrans`), a line last written
  on the receiving CPU, which moves to the next reader if the counting
  goes; the counters and their lock were about 0.08 us a READ.  Not
  kept, and not to be tried again.
- **The slot table, round 162**: preallocated slots gained nothing.

**Nor are the two round 211 left untried**: round 212 (28 and 29
November) took both.

- **The socket's lock** (`release_sock` after `tcp_recvmsg`, 0.21 us a
  READ here): the client read its stream with `->read_sock`
  (`b171560bd0e01`), which took the socket's lock and release pairs
  from 0.384 to 0.098 us a READ but moved the cost to the completion's
  `queue_lock`, about 0.1 us a READ net and no gain in the runs; Mike
  had it dropped to `patches/client/dropped/0004-...` (tip before
  `kernel-7.3/canary.pre-drop-rs`).  The receiving kworker already
  runs on its socket's interrupt CPU (91%, t2-r1884), so placing it
  has nothing to give.
- **The NIC transmit queue's lock** (`sch_direct_xmit`, 0.12 here):
  not waited for, its line moved by the about six CPUs that send on a
  transport; keeping it still means fewer senders a transport, which is
  what `sunrpc.nconnect_percpu=Y` did and lost (round 211, 41% of
  IOPS).  Judged about 1% at most and not recommended alone.

So every lock this round names has been tried, or judged not worth it,
in rounds 138, 162, 211 and 212.
