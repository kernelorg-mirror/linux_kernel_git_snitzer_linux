# Round 190: where a READ reply's transmit wait goes

Mike, 24 November: "start round 190 with the transmit trace", after
rounds 187 to 189 (`../189-unsent-share/README.md`, "What rounds 187
to 189 say"): however the send bound counts, a connection takes a READ
only as a reply goes out, and each reply waits about 150 to 190 us from
its send until the NIC has it (0.40 to 0.49 MB a socket at about 2.6
GB/s).  This round measures where that wait goes and changes nothing.

## The trace

[tx-wait.bt](tx-wait.bt), on nfsd's sockets, one sample a socket at a
time:

| stage | from | to |
|---|---|---|
| tcp | `tcp_push()` of a send | `__tcp_transmit_skb()` of the skb reaching its end |
| build | `__tcp_transmit_skb()` | `__ip_queue_xmit()` of its clone |
| qdisc | `__ip_queue_xmit()` | `xeu_start_xmit()` (IP, fq_codel, the driver's lock) |
| nic | `xeu_start_xmit()` | `tcp_wfree()` (the NIC's read and the transmit completion) |

and TSQ's releases (`tcp_tsq_handler()`: a socket held at its 256 KiB
below TCP, `tcp_limit_output_bytes`, freed by a completion), the
transmitted skbs' sizes and the bytes below TCP at each transmit.  xeu
offers no TX coalescing setting (`ethtool -c`: not supported).

[tx-trace.sh](tx-trace.sh) `<n>`: one READ pass, round 186's
`frame.sh` (its samples from the load's 20th second), and the trace
from the 27th second for 8 s, so it does not touch the frame.  On EF5C
at the settled setting: t2-r1625.

## t2-r1625: the wait is the NIC's, and TSQ passes it back to TCP

24 November, 21:39 to 21:44, EF5C at the settled setting.  **82.08
GB/s, PASS**, no new kernel warning, "the settled setting" after.

| | t2-r1625 | beside: round 104's contrast |
|---|---|---|
| drives | 8 at 100% busy, 12.8 reads in flight | 104.58 GB/s with local fio |
| wire | 82.08 GB/s, 41 a port | 98.31 with iperf3 `-Z` |
| DMA | 164.2 GB/s | |
| memory, a byte sent | 103.4 GB/s, 1.26 | ~140 both ways mixed |
| cache fills | 94.1 GB/s | |
| below TCP, Send-Q, not sent a socket | 0.15, 0.50, 0.24 MB | |

The trace (8 s from the load's 27th second, `t2-r1625/tx-wait.txt`):

| stage | mean | spread | samples |
|---|---|---|---|
| tcp: a send unsent in TCP until transmitted | **57 us** | 4 to 512 us, 31% over 64 | 2.0 M |
| build: `__tcp_transmit_skb()` to IP | 2 to 4 us | | 362 |
| qdisc: IP and fq_codel to `xeu_start_xmit()` | 8 us | 2 to 32 | 375 |
| nic: `xeu_start_xmit()` to `tcp_wfree()` | **87 us** | 64 to 128 for 89% | 372 |

- The skbs go down at 32 to 64 KiB (95%), 1.41 M a second.
- At 87% of transmits the socket already has 128 to 256 KiB below TCP
  (truesize), at TSQ's limit (`tcp_limit_output_bytes` 256 KiB).
- `tcp_tsq_handler()` ran 4.84 M times in 8 s, about 19,000 a second a
  socket: TSQ held the sockets and a transmit completion let them go
  again, on nearly every completion.
- The skb stages were sampled one skb a socket at a time, and a sample
  lost at a drop or retransmit stops that socket's sampling, so they
  have few samples.  Fifteen `build` samples over 32 s are of such
  stale starts and are left out.  The `tcp` stage is sampled at every
  send.

So of the ~150 us a reply waits, about 87 us is between the driver
taking the skb and its completion.  Most of the 57 us in TCP is
waiting for those completions, because TSQ will not send more until
one frees space below the socket.  Per port, 87 us at 0.7 M skbs a
second is about 61 skbs, 3.9 MB, in the NIC or waiting for its
completion.  Little's law alone cannot say whether those bytes are
queued for the wire (a port carrying 41 GB/s against iperf3's 49) or
already sent and waiting for the completion to be reported (xeu's TX
NAPI).  Only the second can be bought back without the wire.
