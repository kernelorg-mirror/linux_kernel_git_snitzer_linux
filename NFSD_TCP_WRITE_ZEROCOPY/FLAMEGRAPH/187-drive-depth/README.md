# Round 187: the drives' depth apart from the send bound

Mike, 24 November: "start round 187 with the drives' depth apart from
the send bound", from round 186 (`../186-read-pass-profile/README.md`):
on EF5C the READ pass reads 82.28 GB/s with each drive about 12
commands deep, and the send bound (`svc_rtc_send_max` 1.5 MiB a
connection, 48 MiB over 32) is full, shared about evenly between the
READs on the drives (24 MiB) and the replies in the sockets (26 MB).

## The change

`cc919f3c02c8e` ("SUNRPC: Count a parked rtc call's reply from its
queueing"): a parked READ's reply is no longer counted against the
bound from its park (`svc_rtc_park()`), but from
`svc_rtc_queue_reply()`, as a synchronous call's is since round 184,
until its rqst is released.  The drives' depth is left to the parked
ceilings already there: `SVC_RTC_CONN_PARKED` (32) calls a connection
from submit to release, and `svc_rtc_parked_max()` (32 a thread) a
service.

**The risk is the one the park's promise was made for.**
`cc29557c11fce` ("SUNRPC: Count a parked call's reply against the send
bound") found that without it a READ load at a 128 KiB bound left 1.3
MB unsent a socket, about 50 MB of replies over 32 connections, past
the system cache.  Here the connection's 32-call ceiling caps the
overshoot (at most 32 replies past the bound), and the send path has
changed since (round 184's batch).  The A/B's frame columns (Send-Q
and not sent a socket, memory a byte, cache fills) show whether the
backlog spills again; if it does, the next step is a byte budget of
its own for the READs on the drives.

sunrpc 9510 (`951088F9D84CFEB1673D030`), `build-sunrpc.sh` into
`/var/tmp/zc-run-logs/sunrpc-187-reply`, its exports EF5C's; the stack
`…/sunrpc-187-reply/stack` is stackF with that sunrpc.

## The A/B

[ab-depth.sh](ab-depth.sh): 9510's stack (G) into `updates/` and the
svc_rtc suite on it (the A/B only on 47 of 47), then READ passes in
turns, t2-r1619 G, r1620 F, r1621 G, r1622 F, each round 186's
`frame.sh`; F (EF5C) put back after.  If G holds: the WRITE pass and
IOPS runs, which a parked READ's accounting reaches too.
