# Round 188: the send bound counts only what is not yet transmitted

Mike, 24 November: "start round 188 with option 1", after round 187
(`../187-drive-depth/README.md`): the drives' depth cannot be raised
apart from the replies' backlog, but the bound spends part of its
budget on bytes that no longer need the system cache.  In round 186's
framed pass (t2-r1618, EF5C, 82.28 GB/s) a socket's Send-Q of 0.64 MB
was 0.22 not yet sent, 0.18 below TCP awaiting the NIC's transmit
completion, and 0.24 transmitted and waiting only for the client's
ACK: about 7.7 MB over 32 connections of the 48 MiB budget, already
read by the NIC.  Given to the drives instead, about 4 reads a drive
more (12 to 16).

## The change

`b385fe4f25451` ("SUNRPC: Count only an rtc connection's
untransmitted bytes as held"): `svc_rtc_held()` counts the socket's
unsent bytes (`write_seq - snd_nxt`, as `tcp_stream_memory_free()`
does), those below TCP (`sk_wmem_alloc`) and the parked calls'
promises, instead of `sk_wmem_queued` and the promises.  A connection
held at the bound is still called back by the ACKs after its
transmits (`svc_write_space()`).  The bound stays at 1.5 MiB.

sunrpc 02A5 (`02A5268205EB0B111D68FFE`), `build-sunrpc.sh` into
`/var/tmp/zc-run-logs/sunrpc-188-notsent`, its exports EF5C's; the
stack `…/sunrpc-188-notsent/stack` is stackF with that sunrpc.

## The A/B

[ab-notsent.sh](ab-notsent.sh): 02A5's stack (G) into `updates/` and
the svc_rtc suite on it (the A/B only on 47 of 47), then READ passes in
turns, t2-r1620 G, r1621 F, r1622 G, r1623 F, each round 186's
`frame.sh`; a G pass under 77.6 GB/s stops it.  F (EF5C) put back
after.  If G holds and gains: the WRITE pass and IOPS runs.
