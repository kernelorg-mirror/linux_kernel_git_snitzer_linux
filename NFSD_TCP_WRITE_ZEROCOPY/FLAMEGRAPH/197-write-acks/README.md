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
