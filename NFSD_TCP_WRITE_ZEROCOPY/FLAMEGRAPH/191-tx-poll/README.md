# Round 191: when xeu reports a transmit completion

Mike, 24 November: "start round 191 with the xeu_tx_poll trace", after
round 190 (`../190-tx-wait/README.md`): a READ reply's skb waits about
87 us from `xeu_start_xmit()` to its `tcp_wfree()`, and TSQ holds TCP
back until it does.  That is either the wire (bytes queued ahead of it
on its TX queue, a port at 41 GB/s against iperf3's 49) or the
completion reported late after the NIC sent it (xeu's TX interrupt and
NAPI).  Only the second can be bought back without the wire.

## The trace

Each TX ring has its own interrupt on its own CPU (port a's Tx-0 to 3
on CPUs 1, 3, 5, 7; port b's on 57, 59, 61, 63), apart from the RX
rings on the even CPUs, so a ring is its CPU in
[tx-poll.bt](tx-poll.bt).  xeu has no BTF, so nothing of its own
structs is read.  One nfsd skb in eight, by address:

| stage | from | to |
|---|---|---|
| wire | `xeu_start_xmit()` | the TX interrupt of the poll that frees it |
| irq | the TX interrupt (`xeu_napi_intr()`) | `xeu_tx_poll()` |
| batch | `xeu_tx_poll()` | its `tcp_wfree()` in that poll |

with the bytes BQL had queued ahead of the skb on its TX queue at
xmit (`dql.num_queued - num_completed`).  At a queue's share of a port
(41 GB/s over four queues, about 10 GB/s), those bytes take
ahead / 10 us to send: if `wire` is about that, the wait is the wire;
if it is much longer, the NIC reports late (interrupt moderation in the
card, which `ethtool -c` cannot reach).  Also each poll's skbs freed,
the gap between a ring's polls, and polls with no interrupt before
them (re-polls at the budget of 64).

[tx-poll.sh](tx-poll.sh) `<n>`: as round 190's, one READ pass with
round 186's `frame.sh`, the trace from the load's 27th second for 8 s.
On EF5C at the settled setting: t2-r1626.

## t2-r1626: completions are reaped promptly; the skbs wait in the NIC's queue

24 November, 21:52 to 21:56, EF5C at the settled setting.  **82.37
GB/s, PASS**, no new kernel warning, "the settled setting" after.

| | t2-r1626 | beside: round 104's contrast |
|---|---|---|
| drives | 8 at 100% busy, 12.2 reads in flight, 10.2 to 10.4 GB/s each | 104.58 GB/s with local fio |
| wire | 82.37 GB/s | 98.31 with iperf3 `-Z` |
| DMA | 164.7 GB/s | |
| memory, a byte sent | 106.3 GB/s, 1.29 | ~140 both ways mixed |
| cache fills | 94.5 GB/s | |
| below TCP, Send-Q, not sent a socket | 0.18, 0.59, 0.29 MB | |

The trace (8 s from the load's 27th second, `t2-r1626/tx-poll.txt`;
the sampling by address took about one nfsd skb in four, not eight):

- **xmit to `tcp_wfree()`: 66 us** on average (2.47 M skbs; 64 to 128
  us for 63%).
- **BQL had 658 KiB queued ahead of an skb at xmit** on its TX queue on
  average, 512 KiB to 1 MiB for 76%.  At the 10.3 GB/s a queue carries
  (41 GB/s a port over four), 658 KiB takes 65 us to send: the 66.
- **The completions are reaped every 8 to 32 us**, and nearly all
  without an interrupt.  3.72 M TX polls ran in 8 s against 60,632 TX
  interrupts: 99% of polls are NAPI's deferral, `napi_defer_hard_irqs`
  2 and `gro_flush_timeout` 10 us (`settled.sh`, 30 October), bringing
  the poll back from its timer.  Each poll frees 2 to 8 skbs.  Where
  there was an interrupt, the poll began 1 to 3 us after it, and the
  skb was freed 7 us into the poll.
- So an skb's completion is reported at most one poll gap after the
  NIC completes it, about 10 to 20 us of the 66.  The rest, about 45
  to 55 us, is the skb waiting behind about 0.5 MB on its TX queue for
  the NIC to send it.  **The wait is the NIC's sending, not its
  reporting.**

Each port carries 41 GB/s from four TX queues that are never empty, so
the NIC is sending as fast as it sends these skbs, at about 10 GB/s a
queue.  Round 104 (`../104-rx-cpus/README.md`, "Why the queues drain
slowly") found one queue carrying 17.8 GB/s for iperf3 `-Z`, with skbs
of the same shape (55 to 60 KB, 4.6 frags, 7.7 KB segments) and the
same 47 us from transmit to consume.  It laid the gap on memory: then
1.60 bytes a byte at 73 GB/s.  Now it is 1.29 at 82 GB/s, and the
queues still drain at about 10 GB/s each.

The drives' 12 reads in flight follow from this: the send bound
admits a READ as a reply goes out, and the replies go out at what the
NIC's four queues a port send.
