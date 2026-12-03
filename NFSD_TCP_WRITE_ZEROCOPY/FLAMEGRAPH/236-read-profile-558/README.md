# Round 236: a READ pass profiled on server 558 and client 559

## Why

Mike, 1 December: "run a READ pass with profiling so we might see if
there is something new worth fixing in a new round".  Round 232: the
server on build 558 (rebased onto 7.3-stable v7.3.7, the same source
as the client's 559) reads as 553 did, six passes at a mean of 79.94
GB/s against 79.91, none at the mark of 81.0, the drives in their slow
state (about 9.7 to 10.3 GB/s each).  WRITE and IOPS held.

What was looked up first: the last server profile of a READ pass is
round 200's t2-r1724 (26 November, build 546 with its `updates/`
stack, 81.65 GB/s): 120.81 us of server CPU a READ (a READ is 256
KiB), TCP/IP send 25.97, softirq (other) 17.39, TCP/IP receive 11.54,
xeu 10.73, skb and page free 9.38, block and NVMe 8.93, sunrpc 8.35.
The server profiles since (rounds 213 to 215, t2-r1912 to r1916) are
IOPS runs, not comparable.  The last client profile of a READ pass is
round 233's t2-r2030 (client 559, server 553, 80.52 GB/s): 106.93 us
a READ, TCP/IP receive 50.94 (`memcpy` 36.91), the NFS client 22.24,
mlx5 9.14; no new outlier against 545's t2-r1725.

## What it runs

[prof236.sh](prof236.sh): one READ pass at `RUNTIME=55` and, from the
load's 25th second, 8 s of `perf record -a -g` at 999 Hz on both hosts
at once, each with its READs counted: the server's charged to stages
by round 160's `stages.awk` (nfsd's CPUs and the rings'), the client's
by round 161's `cstages.awk`, leaves and flame graphs for each.  Both
data files in `/dev/shm`, not on root (4.5 GB free).  Profiling both
at once costs the pass a little, so its rate is not a READ pass of
record.

What to look for: a stage or leaf on the server that is new against
t2-r1724, or has grown, beside the client's against t2-r2030; and
where the time goes with the drives the limit.

## Results (1 December, 20:47 to 20:53)

**t2-r2049: PASS, 82.24 GB/s**, no new kernel warning, the drives in
their fast state this pass (a 10.3 to 10.4, b 10.2 to 10.3 GB/s each),
so the profiles are of a pass at the mark.  Against the frame (round
104: the drives read 104.58 locally, the ports send 98.31 with iperf3
`-Z`), NFS reads 79% of the drives and 84% of the wire, the drives
100% busy as in every pass: they, not either host's CPU, are the
limit.

**The server, 109.22 us a READ against t2-r1724's 120.81** (2.52 M
READs in the window): nfsd's CPUs 70.55, the rings 38.67 (38.99).

| stage | t2-r1724 (546) | t2-r2049 (558) | change |
|---|---|---|---|
| TCP/IP send | 25.97 | 30.03 | +4.06 |
| sunrpc (rtc, dispatch) | 8.35 | 13.13 | +4.78 |
| NIC driver (xeu) | 10.73 | 10.25 | -0.48 |
| block, NVMe, iomap | 8.93 | 8.62 | -0.31 |
| skb and page free | 9.38 | 8.43 | -0.95 |
| nfsd READ and XDR | 5.72 | 6.56 | +0.84 |
| RPC receive (socket) | 6.17 | 6.54 | +0.37 |
| softirq (other) | 17.39 | 5.31 | -12.08 |
| TCP/IP receive | 11.54 | 5.06 | -6.48 |
| XFS | 2.93 | 3.28 | +0.35 |
| TCP ACK processing | 4.11 | 2.94 | -1.17 |

**The client, 107.02 us a READ against t2-r2030's 106.93**: the same
stages within 0.7 us (TCP/IP receive 51.59, `memcpy` 37.63 against
36.91, the NFS client 21.91, mlx5 9.18); no new leaf.

**What is new on the server, by leaf** (nfsd's CPUs unless named):

- **`svc_reply_tx_discard_mark`, 1.05 us a READ, with
  `sunrpc.svc_reply_tx_discard` N.**  558 carries round 205's RI
  prototype (`DROP: SUNRPC: mark sent reply pages for a read that
  invalidates`, `55c1331b2767e` here), whose mark is called for every
  reply and, with the switch off, still walks each of the reply's
  pages (16 for 256 KiB) through `svc_reply_page_keepable()` and
  `PageChecked()` to clear a mark nothing set.  Not in t2-r1724's
  kernel.  A return before the loop when it is not marking (or the DROP
  commits out of the build) takes it away; about 1% of the server's
  CPU a READ, none of the READ rate while the drives are the limit.
- **`svc_reply_recycle_take`, 3.47 us a READ** (1.14 in t2-r1724),
  from `__svc_alloc_arg`.  Not new: round 205 measured it at 3.17 us
  at `svc_reply_tx_volatile` N, a recycled page's lines coming back
  from the ring CPU that dropped TCP's count on it.
- **On the rings, `skb_release_data` 4.02 us (0.50), from
  `skb_attempt_defer_free_tx`, with `handle_softirqs` 3.17 less**: a
  free that moved within the rings' work (their total 38.67 against
  38.99), not a new cost.
- **`kmem_cache_alloc_node_noprof` +1.04, `xeu_tx_tso` +1.00** on
  nfsd's CPUs, within TCP/IP send's +4.06; the softirq and receive
  stages 18.6 us less.

So nothing new costs the READ rate: the server is 11.6 us a READ
cheaper than on 26 November, the client the same as on 553, and the
pass is decided by the drives.  The one thing new and wasted is the
discard mark's walk with the switch off.
