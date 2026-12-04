# FLAMEGRAPH round 197: the pure ACKs a WRITE's read sends

Mike, 26 November: "start round 197 on the ACKs, trace the window
first".  Round 196's profile at 256 KiB WRITEs (t2-r1702, step 5 of
`../196-write-writebacks/README.md`) has TCP's pure ACKs at 7.0% of
nfsd's samples: 5.5% sent by `__tcp_cleanup_rbuf` once `->read_sock`
has read, 1.4% by `__tcp_ack_snd_check`.  The reply, 300 us or more
after its record is read, carries an ACK of its own.  Before any
change: which of `__tcp_cleanup_rbuf`'s tests sends each ACK, and how
much of the window the client still had when it went.

`__tcp_cleanup_rbuf` sends one when either test holds:

- **the delayed ACK's**: an ACK is scheduled and more than one
  `rcv_mss` is unacknowledged, or a pushed segment came and the read
  emptied the queue;
- **the window's**: the window the client was last given (`rcv_wup +
  rcv_wnd - rcv_nxt`) is at most half the clamp, and the window that
  could be offered now is at least twice it.

## Step 1: the trace

`ack.bt` (port 2049's sockets only) takes both tests' inputs at each
call, counts each `tcp_send_ack` inside it by the test that sent it,
with the window left to the client as a share of the clamp and the
bytes unacknowledged, and counts the ACKs sent outside it.
`ack-w.sh <n>` runs it for 8 s inside a `write-check.sh` pass on EF5C
at `common.sh`'s setting.

## Step 1's result: the ACKs open a window the client waits on

t2-r1703, 78.74 GB/s PASS with the probes; 3,500,780 WRITEs counted
from the probes' start to their end (attach included, so the counts a
WRITE below are lower bounds).

| | count | a WRITE, at least |
|---|---|---|
| `__tcp_cleanup_rbuf` calls | 6,095,862 | 1.74 |
| pure ACKs it sent: the delayed ACK's test, more than one mss unacked | 3,929,130 | 1.12 |
| the window's test | 153,709 | 0.04 |
| neither test as taken at entry | 75,849 | 0.02 |
| pure ACKs sent outside it | 385,474 | 0.11 |

- **The clamp is less than one record:** `window_clamp` averages 238
  KiB on the 512 KiB held buffer, and the window offered (`rcv_wnd`)
  186 KiB, against a 256 KiB WRITE.  A connection cannot carry one
  whole record without an ACK from the server on the way.
- **94% of the reads' ACKs are the delayed ACK the softirq held**: an
  ACK was scheduled and 32 to 256 KiB was unacknowledged (the bulk),
  held because with the data still queued the window could not be
  raised; the read frees it and the ACK goes.
- **The client was waiting for them:** when the read's ACK went, the
  window left to the client was under 5% of the clamp for 27% of them
  and under half for 79%.
- The connections are in pingpong mode (`icsk_ack.pingpong` 4 or more
  on all but a few hundred calls), from the replies.

**So the read's ACK is not waste, and suppressing it would stall the
client**: it is how the window reopens when the record is read, and
the reply, 300 us or more later, comes too late to carry it.  Moving
it to the softirq (the next segment's `__tcp_ack_snd_check`) would
only move its cost to the rings.  Fewer ACKs would need a window of
more than one record, which is more of the region held on the wire
(AGENTS.md: the footprint is not to grow).  What is left is each
send's cost: every pure ACK and reply goes through `__dev_xmit_skb`
(4.8% of nfsd's samples), with each port's 4 transmit queues under
`fq_codel`.  That has been tried, and is not a candidate again:
`pfifo_fast` saved nothing for WRITEs (round 07) or 4 KiB READs
(round 135), `noqueue` dropped sends (round 31), and more transmit
queues or XPS spread were not kept (round 32, Mike: "its not helpful
and it bloats the region use").

**Round 197 ends here, no change** (Mike, 26 November: "we already
tried pfifo_fast in a previous round").  Of round 196's other
candidates the DRC is off the table for anything but changes that
keep its behaviour exactly (round 100, Mike's decision of 13
November), and the rest have rounds of their own (`fh_verify` 110 and
113, the loan's release 16, 24 and 38).
