# FLAMEGRAPH round 202: the client's ACKs

Mike, 26 November: "start round 202 on the client's ACKs".  From
rounds 200 and 201: with the client's RX rings at 256 (settled) the
client copies a third cheaper and sends half again as much a READ,
nearly all ACKs (TCP/IP send 2.5 us a READ against 1.7 at 1024,
t2-r1725 against t2-r1705), and the server takes them on its rings.
At the settled 1.25 MiB bound each socket's Send-Q is about 0.37 MB,
0.19 not sent, 0.09 below TCP and about 0.09 sent and awaiting the
client's ACK.  The bytes in flight, the drives' and the sockets',
are over the 32 MiB system cache (round 201, step 6).

## Step 1: count them

[ack-client.sh](ack-client.sh): READ passes with the client's rings at
256 (t2-r1748) and 1024 (t2-r1749).  From each load's 20th second, 8 s
of [ack-srv.bt](ack-srv.bt) on the server (each ACK it takes on port
2049, pure or with a call, and the bytes it newly acknowledges), and on
the client a perf probe at `tcp_send_ack` (each ACK charged to its
caller) with its OutSegs, DelayedACKs and TCPAckCompressed, a count a
client NFS READ.
