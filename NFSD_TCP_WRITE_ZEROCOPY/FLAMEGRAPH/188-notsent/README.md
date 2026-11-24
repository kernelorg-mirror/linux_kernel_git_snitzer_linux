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

## The run: the unsent backlog takes the budget (24 November, 20:46 to 20:56)

The svc_rtc suite on 02A5: **47 of 47**, no kernel warning
(`/var/tmp/zc-run-logs/kunit-svcrtc-188-02a5.out`).

**t2-r1620 on 02A5: 75.76 GB/s, FAIL**, no new kernel warning; under
the 77.6 mark, so the A/B stopped there (t2-r1621 to r1623 did not
run) and put F back: EF5C running and in `updates/`, "the settled
setting", no client connected.

| | t2-r1618 (EF5C) | t2-r1620 (02A5) |
|---|---|---|
| GB/s | 82.28 | **75.76** |
| DMA GB/s | 164.6 | 151.5 |
| memory GB/s, a byte sent | 107.9, 1.31 | **132.8, 1.75** |
| cache fills GB/s | 94.4 | 85.4 |
| Send-Q a socket: not sent / below TCP | 0.64 MB: 0.22 / 0.18 | **1.23 MB: 0.69 / 0.30** |
| drives' reads in flight | 11.7 | **9.3** |
| each drive | 10.2 to 10.4 GB/s | 9.4 to 9.5 |
| rings a / b, nfsd's CPUs | (r1616: 22 / 24%, 26%) | **35 / 36%**, 22% |

The budget freed did not go to the drives, which ran shallower (9.3
against 11.7): it went to the backlog not yet transmitted, 0.99 MB a
socket against 0.40, about 32 MB over 32 connections, the whole
system cache.  The bytes transmitted and awaiting their ACK had been
part of what held the unsent backlog down: with them out of the
count a connection admits READs until 1.5 MiB waits to be
transmitted, the replies outrun the transmits, and every new READ
finds the bound spent on replies waiting for the NIC.  The rings ran
busier (35% against 22 to 24%) and memory per byte rose with the
spill.

**Dropped:** `b385fe4f25451` is dropped from the branch, without a
revert (Mike's wish for round 187's pair); the tip before is kept as
`kernel-7.3/canary.pre-drop-188`, the only place it is now.  The code
is as before the round.  02A5's build stays in
`/var/tmp/zc-run-logs/sunrpc-188-notsent`.

## What rounds 187 and 188 say together

Both changes gave the bound's budget a way past the backlog, and both
times the backlog took it: what limits the replies waiting for the NIC
is not a budget but how fast they are transmitted.  Round 187 let the
drives fill the sockets (2.07 MB unsent a socket); round 188 let the
work items do it (0.69).  At the settled bound the backlog stays at
about 0.40 MB a socket waiting for the NIC because the bytes on the
wire count too, and the drives get what is left.  More depth for the
drives needs the replies to be transmitted sooner after they are
queued: the send path from the work item's batch through TCP's
256 KiB below the socket to the rings' transmit completions.
