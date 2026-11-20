# Round 172: the server's TCP send of a READ's reply

Mike, 20 November: "go with option 3, the server's TCP send".

Round 171's server profile (`t2-r1283`) put 2.57 µs a READ (raw)
under the reply's `tcp_sendmsg`, from `svc_rtc_drain_sends()`:

| part | raw µs a READ |
|---|---|
| `tcp_write_xmit` → `__tcp_transmit_skb` (IP 0.97, of it qdisc and driver 0.57) | 1.14 |
| `tcp_write_xmit`'s own: new data sent and RTO 0.13, loss probe 0.06, clock 0.07, **an skb alloc and `skb_split` (`tso_fragment`) 0.07+** | 0.48 |
| `skb_splice_from_iter` (the reply's pages) | 0.26 |
| `release_sock`: the backlog's ACKs, sends pushed from them | 0.23 |
| `tcp_send_mss`, the send's skb alloc | 0.15 |

The qdisc was tried in round 135 (`pfifo_fast` saved nothing).  The
lead here: with a 7792-byte MTU a 4 KiB reply fits one segment, so a
split means skbs holding more than one reply, cut at a window.

## Counting the sends

`count-sends.sh 1285`: one IOPS run with `sends.bt` (bpftrace) for
8 s from the load's eighth second, on port 2049's sockets: sends,
transmits and their lengths, `tcp_write_xmit` calls, splits and where
they cut, the driver's xmits, and the READs in the window.
