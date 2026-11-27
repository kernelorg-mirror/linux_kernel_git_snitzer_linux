# Round 205: the TX idea, a reply's pages freed when the NIC has sent them

Mike and David Flynn, 27 November: "be as aggressive as possible about
invalidating TX buffers (the moment they are sent and don't wait to see
if retransmits are needed ...), if there is loss then you re-read.
Reuse that buffer in LIFO at that point."  Then: "I want to fully
explore 'the TX idea'" (stages 0 to 2 of the plan below).

Today a reply's pages are spliced into TCP (`MSG_SPLICE_PAGES`), which
holds them until the client acknowledges them; `svc_reply_recycle`
(128, round 181) then keeps them on a per-CPU FIFO until their count
is back to the FIFO's one reference.  xeu frees a sent skb only from
its TX completion ring (`xeu_tx_poll()`, `napi_consume_skb()`,
`xeu_drv.c:971`), so `tcp_wfree()` on TCP's sent clone runs once the
NIC has read the bytes (round 104 found the same for spliced and
zero-copy skbs).

What the earlier rounds say:
- **Round 181**: READ passes at `svc_reply_recycle` 0 (the page
  allocator's per-CPU lists, last in first out) read 82.09 and 82.11,
  at the FIFO of 128 82.21 and 82.45: the order of reuse at the ACK does
  not move the rate.
- **Round 193/194**: a reply's page is 357 us old at its transmit
  completion, against the system cache's ~360 us turnover, and "a
  quicker recycle cannot beat that by much".
- **Round 104**: in its zero-copy recycle the NIC drained reused pages
  five times slower (127 against 25 us); why was not found (not the
  SMMU: none is registered).
- **Retransmits** are 0 to 3 in an IOPS run and 0 to 150 in a READ
  pass at the 1.25 MiB bound (rounds 199, 201).

The plan: stage 0 measures what freeing at transmit completion would
take out, with no change; stage 1 frees a reply's pages onto a LIFO
when the NIC has read past them, with TCP's retransmit of such data
resetting the connection (the client resends; READs are idempotent);
stage 2 re-reads the data for a retransmit instead of resetting.

## Stage 0

[stage0.sh](stage0.sh) `1761 1762`: round 186's framed READ pass
(`frame.sh`) and [txack.bt](txack.bt) from the load's 28th second for
5 s, after the frame's window, on the server's NFS sockets:
`tcp_wfree()` gives the highest sequence the NIC has finished with; at
each `tcp_ack()` return, that less `snd_una` is what TCP holds only for
a retransmit (the freeable bytes); for one segment a socket at a time,
the time from its transmit completion to the ACK that covers it; and
every retransmit.  [stage0-read.sh](stage0-read.sh) reads it.

t2-r1761's trace is withdrawn: by `tcp_wfree()` the IP layer has
written over the clone's control block, and its sequences were garbage.
The trace takes them from the clone's TCP header since
(`4dc9ccb725075`).

## Stage 0's result: about 3 to 5 MB, freed some 80 us sooner

Both passes PASS with no new kernel warning, the settled setting before
and after.

| run | GB/s | DMA | server memory | a byte sent | cache fills | below TCP a socket | Send-Q a socket (not sent) | drives' reads in flight |
|---|---|---|---|---|---|---|---|---|
| local fio alone (contrast-c1) | 104.58 | 104.6 | 103.9 | | 106.3 | | | up to 64 |
| iperf3 `-Z` alone (contrast-c2) | (wire 98.31) | 98.3 | 97.6 | 0.99 | 7.0 | | | |
| t2-r1742 (settled, round 201) | 82.19 | 164.4 | 96.7 | 1.18 | 94.6 | 0.09 MB | 0.35 MB (0.17) | 13.2 |
| t2-r1761 | 81.51 | 163.0 | 92.9 | 1.14 | 94.0 | 0.08 MB | 0.35 MB (0.21) | 13.9 |
| t2-r1762 | 81.34 | 162.7 | 98.7 | 1.21 | 94.0 | 0.08 MB | 0.38 MB (0.21) | 14.0 |

t2-r1762's trace, 32 sockets, no retransmit:

| a socket, at each ACK | MB |
|---|---|
| sent, not yet acknowledged (`snd_nxt - snd_una`) | 0.25 |
| of it, the NIC has finished with (freeable) | **0.16** |
| of it, still below TCP (qdisc and NIC) | 0.09 |
| not yet sent (`write_seq - snd_nxt`) | 0.10 |

- **Freeable: 0.16 MB a socket, 5.2 MB over the 32**, at the ACKs; the
  frame's samples, which are by time and not at ACKs, give 0.38 - 0.21
  - 0.08 = 0.09 MB a socket, 2.9 MB.  So stage 1 would take **about 3
  to 5 MB** out of the ~37 MB in flight (26 on the drives, 11 in the
  sockets).
- **The NIC's completion to the ACK: median 64 to 128 us**: 1.54 M
  segments followed, 45% within 64 us, 81% within 128, 99.6% within
  256.  Freed at its completion, a page would come back some 80 us
  sooner than at the ACK, against its 357 us age at completion.
- **No retransmit** in either pass's 5 s.

Two figures of the trace are not used: its mean completion to ACK
(1,147 samples read a start time not yet written, about the host's
uptime; fixed in txack.bt since), and its bytes the NIC finished with
(97.6 GB/s for an 81.3 GB/s pass, 1.72 M completions a second of 55
KiB; not yet understood, and neither ratio above depends on it).

What stage 0 says for stage 1: freeing at completion would bring the
bytes in flight from about 37 MB to 32 to 34, about the system cache's
32 MiB, and a page back about 80 us sooner.  By round 194's count that
alone does not make a reused page's lines still cached when the next
READ's drive writes them (its age then is its 357 us at completion and
the next READ's ~300 us at the drive).  Whether the smaller footprint
moves the write-backs is for stage 1's passes and the memory columns
to show.
