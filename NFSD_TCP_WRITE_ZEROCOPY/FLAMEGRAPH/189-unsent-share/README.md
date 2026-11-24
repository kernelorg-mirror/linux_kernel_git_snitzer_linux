# Round 189: what waits for the NIC held to a share of the bound

Mike, 24 November: "couldn't you get around that by also constraining
what can be allowed to wait on the wire?  Keep that limit the
equivalent of what 1.5 accomplishes with its more coarse-grained
accounting", "that way we move what can then make use of additional
memory back to the drives that might issue more IO?", then "start
round 189 with that".  Rounds 187 and 188 (`../187-drive-depth/`,
`../188-notsent/`) each gave the bound's budget a way past the
replies' backlog, and both times the backlog took it.

## The change

`b8c66b25cf6b1` ("SUNRPC: Hold an rtc connection's unsent replies to
a share of the bound"): a connection is held at the bound when

1. its bytes not yet transmitted (unsent, `write_seq - snd_nxt`, and
   below TCP, `sk_wmem_alloc`) reach a quarter of `svc_rtc_send_max`
   (`SVC_RTC_UNSENT_SHARE` 4: 384 KiB at 1.5 MiB, near the 0.40 MB a
   socket the whole send queue held them at in t2-r1618), or
2. those and its parked calls' promises reach all of it.

Bytes transmitted and awaiting their ACK, about 0.24 MB a socket in
t2-r1618, no longer count.  With what waits for the NIC held near
0.40 MB, the rest of the bound, about 1.1 MB a connection against
about 0.75 now, can only go to READs on the drives: about 17 a drive
against 12, if the drives take them.  Whatever the parked READs
complete, a connection holds no more than the bound waiting for the
NIC (limit 2), as before.

sunrpc 2553 (`2553A1D5A6B920F03483287`), `build-sunrpc.sh` into
`/var/tmp/zc-run-logs/sunrpc-189-share`, its exports EF5C's; the
stack `…/sunrpc-189-share/stack` is stackF with that sunrpc.

## The A/B

[ab-share.sh](ab-share.sh): 2553's stack (G) and the svc_rtc suite on
it (the A/B only on 47 of 47), then READ passes in turns, t2-r1621 G,
r1622 F, r1623 G, r1624 F, each round 186's `frame.sh`; a G pass
under 77.6 GB/s stops it.  F (EF5C) put back after.  If G holds and
gains: the WRITE pass and IOPS runs.
