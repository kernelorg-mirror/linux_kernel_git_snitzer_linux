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

## The suite on 2553: the share was 0 for a bound of 1 byte

The svc_rtc suite on 2553 (21:05): **46 of 47**, no kernel warning;
`rtc_real_send_full_resumed` failed (`svc_rtc_kunit.c:2477`, no
receive held back; then `:2391`, the client's read of the replies
timed out), so the A/B did not run and F was put back (EF5C, "the
settled setting").  The case sets the bound to 1 byte, and a quarter
of 1 is 0 in integer division: a connection with nothing waiting for
the NIC was over its share, `svc_tcp_has_wspace()` refused every
enqueue, and the work item never ran.  A bound under four bytes
deadlocked its connections; at 1.5 MiB the share is 384 KiB and the
rig would not have met it.

`4d5c7af6a6cee` ("SUNRPC: Do not hold an idle rtc connection at a
bound of a few bytes") rounds the share up (`DIV_ROUND_UP`), so it is
at least one byte.  sunrpc B8E0 (`B8E015A82E2BDFF01A74C0D`),
`build-sunrpc.sh` into `/var/tmp/zc-run-logs/sunrpc-189-share2`, its
exports EF5C's, the stack `…/sunrpc-189-share2/stack`;
`ab-share.sh` now runs B8E0 as G, the suite first again.

## The run on B8E0: no deeper drives, 0.7 GB/s behind (21:08 to 21:25)

The svc_rtc suite on B8E0: **47 of 47**, no kernel warning
(`/var/tmp/zc-run-logs/kunit-svcrtc-189-b8e0.out`).

| | t2-r1621 G | t2-r1622 F | t2-r1623 G |
|---|---|---|---|
| sunrpc | B8E0 | EF5C | B8E0 |
| GB/s | 81.63 | **82.34** | 81.54 |
| DMA GB/s | 163.3 | 164.7 | 163.1 |
| memory GB/s, a byte sent | 118.5, 1.45 | **100.7, 1.22** | 116.8, 1.43 |
| cache fills GB/s | 92.2 | 94.0 | 92.4 |
| Send-Q a socket: not sent / below TCP | 0.56: 0.32 / 0.17 | 0.48: 0.23 / 0.15 | 0.61: 0.35 / 0.17 |
| drives' reads in flight | 12.0 | **12.4** | 12.2 |
| rings a / b, nfsd's CPUs | 24 / 23%, 25% | 22 / 22%, 25% | 23 / 24%, 25% |

All three passed with no new kernel warning.  Mike stopped the A/B
before t2-r1624 (F) ("why are we still running these A/B?"): it had
begun the client's mounts and its fio, which ended on their own; the
client was unmounted, the exports removed, the client's workqueue
scope and irqbalance put back by hand, and the host is at "the settled
setting" on EF5C with no client connected.

The share held what waits for the NIC (0.49 to 0.52 MB a socket
against EF5C's 0.38), but the drives ran no deeper: what waits for
the NIC is at or over its share nearly all the time, so the share is
what holds a connection and the room the bound left goes unused.  A
connection takes a READ only as a reply goes out, so the drives' depth
follows the transmit rate whatever is counted.

**Dropped:** `b8c66b25cf6b1` and its fix `4d5c7af6a6cee`, without a
revert; the tip before is kept as `kernel-7.3/canary.pre-drop-189`.
The code is as before the round.  B8E0's build stays in
`/var/tmp/zc-run-logs/sunrpc-189-share2`.

## What rounds 187 to 189 say

Three ways of counting the bound, and none gave the drives depth:
each reply waits about 150 to 190 us from its queueing until the NIC
has it (0.40 to 0.49 MB a socket at about 2.6 GB/s), and that wait,
not the count, is what holds a connection's admissions.  The next
round measures where the wait goes before changing anything: the work
item's batch to `tcp_write_xmit()`, TSQ's 256 KiB below each socket
(`tcp_limit_output_bytes`), the qdisc, and the rings' transmit
completions (`tcp_wfree()`).
