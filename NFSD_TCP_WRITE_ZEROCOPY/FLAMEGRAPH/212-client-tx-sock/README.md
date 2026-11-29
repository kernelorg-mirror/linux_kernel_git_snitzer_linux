# Round 212: the client's transmit queue and socket locks, by path

Mike, 28 November: "yes, do step 1 from t2-r1871's profile for both
locks, so you can pick between them".  Round 211 left two of the
client's kworker locks untried: the NIC transmit queue's lock in
`sch_direct_xmit` (0.11 us a READ) and the socket's in `release_sock`
(0.20 us).  No new run: [locks212.sh](locks212.sh) splits round 210's
client profile (t2-r1871, `/dev/shm/zc-c161-1871.data` on the client,
one sample 0.0289 us a READ) by the path that took each lock, the
process and the leaf, across every process (an ACK or a softirq can run
in any).  The client's modules have been swapped since, so perf reads
the modules that ran from `/root/zc-ckern/updates-b44504fc86054/`
through a `--symfs` (`/dev/shm/symfs212`), with `--no-inline`.

## The transmit queue's lock: 0.118 us a READ

| path | process | leaf | us a READ |
|---|---|---|---|
| an RPC's send (`xs_tcp_send_request`) | kworker | `_raw_spin_lock` | 0.098 |
| the same | kworker | the contended slowpath | 0.004 |
| `__dev_queue_xmit` from `ip_output`, no TCP caller seen | kworker | `_raw_spin_lock` | 0.008 |
| sends from the receive path (`tcp_v4_rcv`, ACKs among them) | kworker, fio, idle | `_raw_spin_lock` | 0.006 |

## The socket's lock: 0.278 us a READ

| path | process | leaf | us a READ |
|---|---|---|---|
| `release_sock` after `tcp_recvmsg` (the receiving kworker) | kworker | `_raw_spin_lock_bh` | 0.204 |
| `release_sock` after an RPC's send | kworker | `_raw_spin_lock_bh` | 0.036 |
| `lock_sock` for an RPC's send | kworker | the contended slowpath | 0.013 |
| `lock_sock` for `tcp_recvmsg` | kworker | the contended slowpath | 0.001 |
| `tcp_v4_rcv`'s `bh_lock_sock` (the softirq) | kworker, fio, idle | `_raw_spin_lock` | 0.009 |

## What it says

- **Neither lock is waited for.**  96% of the transmit queue's samples
  and 94% of the socket's are on the uncontended path, the locked
  instruction itself: what they cost is the lock's cache line coming
  from the CPU that last wrote it, not a holder.
- **The transmit queue's line is moved by the sends, not the ACKs.**
  The ACKs and other receive-driven sends are 0.006 us.  A transport's
  sends come from the CPUs of the jobs that round-robin onto it (about
  six), and the socket keeps one transmit queue while it has packets in
  flight, so the queue's lock line goes from sender to sender.
- **The socket's line is lost inside each `tcp_recvmsg()`.**  The
  receiving kworker's `lock_sock` costs 0.002 us and its `release_sock`
  0.204: between the two, another CPU wrote the lock's line.  The
  softirq does that when it takes `bh_lock_sock` to deliver a packet
  (to the socket's backlog while the kworker owns it), and the senders
  do it with `lock_sock`.  That the softirq is on another CPU at all
  means the receiving kworker often runs elsewhere than the receive
  interrupt; not yet measured.
- **The cost is one line move per `tcp_recvmsg()`.**  `xs_read_stream()`
  calls it more than once a reply (the record marker, the header, the
  data), so it is paid several times a READ.

## The candidates

1. **The socket's lock: read more per hold.**  Read replies under one
   `lock_sock` hold, as `->read_sock` does (the series' server side
   receives its records that way): one line move for many replies
   instead of several a reply.  The ceiling is most of the 0.204 us,
   about 2% of the client's 9.73 us a READ.  A change to
   `xs_read_stream()`'s receive, the larger of the two.
2. **The socket's lock: keep the receiving kworker on the interrupt's
   CPU.**  Measure first where it runs against the CPU of its socket's
   receive queue.  If they differ, the softirq's backlog writes move
   the line, and placing the work with the interrupt removes that
   share without new code in the receive path.
3. **The transmit queue's lock: fewer sending CPUs a transport.**  The
   only way to keep the line still is fewer CPUs sending on a socket,
   which is what the per-CPU choice did and lost (round 211, part 1:
   41% of IOPS to imbalance).  The ceiling is 0.098 us, about 1%.  Not
   recommended on its own.

## Candidate 2: where the receiving kworker runs (29 November, 00:01 to 00:05)

Mike: "yes, do 2 first then 1".  [rx-place.sh](rx-place.sh) ran
[rx-place.bt](rx-place.bt) for 4 s of one IOPS run (t2-r1884, 4.15 M
IOPS with the probes on, not a result): for each of the 96 sunrpc
sockets, the CPUs `xs_data_ready()` ran on (its packets' arrival, or
a backlog processed in `release_sock()`) and the CPUs `tcp_recvmsg()`
read it on.

| measure | t2-r1884 |
|---|---|
| reads on the CPU of the socket's last arrival | 46.42 M of 50.91 M, **91.2%** |
| a socket's arrivals on its top CPU | 93.3% (6.35 M arrivals) |
| `tcp_recvmsg()` calls a READ | about 3.1 |
| `xs_data_ready()` calls a READ | about 0.38: one wakeup reads about 2.6 replies |

**The receiving kworker already runs on its socket's interrupt CPU**
(xprtiod at scope `cpu`, strict, is queued from the softirq), so the
softirq is not what moves the socket lock's line, and there is nothing
to place.  What moves it are the senders: an RPC's send takes
`lock_sock()` and `release_sock()` on the CPU of the job that sends,
about six of them a socket.  Candidate 2 is closed.

It sharpens candidate 1: 3.1 lock and release pairs a READ (the
record marker, the header, the data, and the `-EAGAIN` that ends a
wakeup) against 0.38 for one hold a wakeup, an eighth as many lines
for a sender to have taken, and as many fewer of `tcp_recvmsg()`'s
fixed costs.
