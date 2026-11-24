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

## The run: the backlog spills (24 November, 20:30 to 20:40)

The svc_rtc suite on 9510: **47 of 47**, no kernel warning
(`/var/tmp/zc-run-logs/kunit-svcrtc-187-9510.out`).

**t2-r1619 on 9510: 61.59 GB/s, FAIL** (the READ mark is 77.6), no
new kernel warning.  Beside round 186's framed pass on EF5C:

| | t2-r1618 (EF5C) | t2-r1619 (9510) |
|---|---|---|
| GB/s | 82.28 | **61.59** |
| DMA GB/s | 164.6 | 123.2 |
| memory GB/s, a byte sent | 107.9, 1.31 | **134.7, 2.19** |
| cache fills GB/s | 94.4 | 71.2 |
| below TCP a socket | 0.18 MB | 0.30 MB |
| Send-Q a socket (not sent) | 0.64 MB (0.36) | **2.60 MB (2.07)** |
| drives' reads in flight | 11.7 | **25.9** |
| each drive | 10.2 to 10.4 GB/s, 100% busy | 7.5 to 8.0, 92% |
| rings a / b, nfsd's CPUs | (r1616: 22 / 24%, 26%) | 28 / 32%, 24% |

The drives went twice as deep, as meant, and the backlog spilled as
`cc29557c11fce` had found: the calls each connection had parked when
it reached the bound completed into its socket, 2.6 MB a socket and
about 83 MB over 32, 66 MB of it not yet sent, against the 32 MiB
system cache.  The NIC read the replies back from memory, 2.19 bytes
a byte sent with memory at 134.7 GB/s near its mixed ceiling of about
140, and the drives, writing into the same memory, slowed to under 8
GB/s each.  The spill feeds itself: replies read from memory are sent
more slowly, transmit completions (which release TCP's 256 KiB below
the socket, `tcp_limit_output_bytes`) come later, and the backlog
grows.  Neither the client's window nor the send buffer held TCP back
(`ss -i` over the connections' lives: rwnd_limited 0.2%,
sndbuf_limited 0%).

**Stopped after the one pass** (a fall of 20 GB/s needs no second):
the script was stopped in its `settled.sh apply` after the swap back
to F, before t2-r1620 began; `settled.sh apply` was run again ("the
settled setting"), EF5C is running and in `updates/`, no client
connected.  t2-r1620 to r1622 did not run.

**Reverted:** `3d307d52b93f8` reverts `cc919f3c02c8e`; the code is
as before the round (`git diff cc919f3c02c8e~1 HEAD -- net include`
is empty).  9510's build stays in `/var/tmp/zc-run-logs/sunrpc-187-reply`.

## What it says

The park's promise is what keeps the backlog in the cache: on this
host the cache bounds what the drives and the sockets may hold
between them, and the drives' depth cannot be raised apart from the
backlog without the backlog growing by the READs they complete.  A
byte budget of its own for the READs on the drives (round 187's
option 2) meets the same arithmetic: whatever the drives hold beyond
what the bound leaves free lands in the backlog when it completes.
Round 106's sweep says the same from the other side (2 MiB a
connection, 76.12 GB/s against 79.03 at 1.5).  More depth needs the
replies to leave sooner after their completion, the send path and its
transmit completions, or each reply to cost the cache less.

## Rebased: the change and its revert dropped

Mike, 24 November: "rebase out the reverted pair".  `cc919f3c02c8e`
and its revert `3d307d52b93f8` are dropped from the branch; the tip
before is kept as `kernel-7.3/canary.pre-drop-187`, the only place
those two are now (this README and `ab-depth.sh` still name them).
The tree is the old tip's (`git diff` empty), and only this round's
two docs commits were replayed.
