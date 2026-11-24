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
