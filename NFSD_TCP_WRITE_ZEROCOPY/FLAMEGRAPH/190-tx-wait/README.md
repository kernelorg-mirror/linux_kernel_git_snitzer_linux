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
