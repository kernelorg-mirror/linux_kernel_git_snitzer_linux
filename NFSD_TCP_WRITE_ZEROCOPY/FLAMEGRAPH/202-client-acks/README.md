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

## Step 1's result: at 256 the client sends a third more ACKs a READ

26 November, 20:03 to 20:14; both PASS with the probes on (t2-r1748
80.29 GB/s at 256, t2-r1749 81.48 at 1024), no new kernel warning, the
rings back at 256 and the settled setting after.  The client's READ
count ran over a longer window than 8 s (`perf record -g` on about
700 k probe hits a second is slow to stop), so the server's 8 s of
ACKs are set against the READs the rate gives in 8 s (GB/s x 8 / 256
KiB), and the client's OutSegs against its own READ count over the
same window.

| run | client RX ring | server ACKs a READ | of them acknowledging nothing | bytes a pure ACK acknowledges | client OutSegs a READ | client ACKs by caller |
|---|---|---|---|---|---|---|
| t2-r1748 | 256 | 2.33 | 0.46 (20%) | 118 KB | 2.63 | `tcp_recvmsg_locked` 78%, `tcp_release_cb` 12%, `tcp_v4_do_rcv` 10% |
| t2-r1749 | 1024 | 1.73 | 0.23 (13%) | 152 KB | 1.87 | 74%, 19%, 7% |

- **At 256 the server takes 35% more ACKs a READ**, each acknowledging
  less (118 KB against 152), and **twice as many that acknowledge
  nothing new** (0.46 a READ against 0.23): window updates or
  duplicates, each an ACK's work on the server's rings for no data.
- **Nearly all are sent from the client's read**, `tcp_recvmsg_locked`
  (its `tcp_cleanup_rbuf` once the NFS client has read): copying
  faster, it reads more often and opens the window more often.  None
  is delayed or compressed (DelayedACKs and TCPAckCompressed 0.00 a
  READ).
- Every ACK the server takes is pure (`end_seq == seq`); none rides on
  a READ call.  The probe's own count of the client's ACKs (0.60 to
  0.68 a READ, against OutSegs' 1.6 to 0.9 past the calls) misses
  some, so only its split by caller is read.

## Steps 2 and 3: why the client ACKs, at 256 and 512

bpftrace 0.21.1 installed on the client (Mike, 26 November: "yes,
install bpftrace on the client and trace the ACKs, then try 2"; `dnf
install bpftrace` from the distribution's repositories, the
unreachable `local-*` and `snitm-kernel` ones disabled for it; it
brought `python3-bcc` and `lldb`).  [cack.bt](cack.bt) on the client,
[ack-srv.bt](ack-srv.bt) on the server, 8 s of each from the load's
20th second; READs from the rate.  The first runs, t2-r1750 (256,
82.30 GB/s) and t2-r1751 (512, 82.21), took the client's ACKs at
`__tcp_send_ack`, which is inlined on its build: the probe never fired
and they give only the server's counts (t2-r1750's client counts also
cover about twice the window).  t2-r1752 and r1753 take each ACK where
it leaves, `__tcp_transmit_skb` with no data.  All PASS, no new kernel
warning, the rings at 256 and the settled setting after.

| run | client RX ring | GB/s | client ACKs a READ: from the read, delayed (>1 mss unacked) | outside the read | window updates | acknowledging nothing new | reads of the socket a READ | client window offered / clamp | server ACKs a READ (acknowledging nothing) |
|---|---|---|---|---|---|---|---|---|---|
| t2-r1752 | 256 | 82.34 | 1.46 | 0.40 | 0.00 | 0.00 | 4.64 | 4.9 / 5.2 MB | 2.31 (0.41) |
| t2-r1753 | 512 | 81.83 | 1.24 | 0.40 | 0.00 | 0.00 | 4.10 | 3.3 / 3.7 MB | 2.00 (0.30) |

- **The client's ACKs are TCP's own: 1.86 a READ at 256, 1.64 at
  512**, nearly all its read's delayed ACK (an ACK scheduled and more
  than one segment unacknowledged when the NFS client reads), the rest
  from the softirq and `tcp_release_cb`.  None is a window update and
  none acknowledges nothing new.
- **The server's "acknowledging nothing" (0.30 to 0.46 a READ) is not
  the client's pure ACKs**: the client sends none.  Most likely they
  are the READ calls (data with no new acknowledgement) that
  `ack-srv.bt` took as pure; its split by `end_seq == seq` is not to
  be read.  Step 1's "twice as many that acknowledge nothing" is
  withdrawn.
- **512 sends 12% fewer ACKs a READ than 256** (1.64 against 1.86;
  the server 2.00 against 2.31), from fewer reads of the socket (4.10
  against 4.64).  One pass each: within what round 199 found 512 to
  cost the client (7% less CPU against 256's 17%, 0.4 bytes a byte of
  memory against 1.25).

**What it says:** nothing in the client's ACKs is waste to cut.  Fewer
would be fewer reads of the socket or a later ACK, and either opens
the server's window later, against keeping its sockets short (round
201).  The ACKs' cost on the server stays as round 200 found it; 256
stays settled.
