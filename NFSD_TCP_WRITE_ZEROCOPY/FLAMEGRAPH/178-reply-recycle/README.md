# FLAMEGRAPH round 178: the reply page recycle for small replies

Mike, 23 November: "for page turnover.. why are we needing to allocate
and free, why not reuse?", then "yes, bring back the recycle for small
replies".

## Why the pages turn over

t2-r1482's sunrpc stage (round 177, "The sunrpc stage of t2-r1482,
taken apart") gave 0.34 us of nfsd's CPU a READ to the reply pages:
`svc_fill_pages()` 0.27 and the release 0.07.  nfsd reads direct
(`io_cache_read` 2), so the drive writes the data into one of the
rqst's own reply pages, and the reply's head is another; both are
spliced into TCP, which holds them until the client's ACK.  The rqst
drops its references at release, so each page's last reference goes
with the ACK, on a ring CPU, and the page goes to that CPU's free
lists, while the nfsd CPU's own lists run empty and refill from the
zone.  Two pages a READ make that one-way trip, about 7 M a second at
3.6 M IOPS.

## What was tried before, and why this is not that

Round 104 reused reply pages twice, both for 1 MiB reads: READ
confinement in the receive region (`svc_tcp_rx_region_reads` Y, 5 to
8.5 GB/s lost and the region's peak nearly tripled) and the recycle of
16 November (`6b942319dcace`, dropped in `fc55a28910833`: reads 62 to
65 GB/s against about 71, the NIC draining recycled pages more slowly;
the zero-copy send with fresh pages did not).  That recycle sent a
reply zero copy under a descriptor of its own whose completion, on the
ACKing CPU, gave the pages back, and took only replies of 64 KiB or
more: no 4 KiB READ ever reached it.  Since then the rtc send FIFO
sends a pass's replies in one `sock_sendmsg()` with
`MSG_SPLICE_PAGES` (`svc_tcp_sendto_batch()`), which a descriptor a
reply would break up.

The tip's `svc_reply_recycle` leaves the send as it is.
`svc_xprt_release()` keeps the rqst's references to its reply pages on
a FIFO of the releasing CPU's, and `svc_fill_pages()` takes pages from
the head of its CPU's FIFO once each is back to the FIFO's one
reference, before it calls the page allocator; the ACK's put is then a
decrement on the ring CPU, not a free.  Plain order-0 pages only (no
mapping, not on the LRU, not charged, not page_pool's); a FIFO at its
limit lets its oldest go.  `svc_reply_recycle_stats`: kept, reused,
evicted (let go at the limit), busy (fills that found the head still
held), held.

## The A/B

sunrpc 4F73 (`4F73FD2A0618BECBEA25630`, `$L/sunrpc-178-recycle`, built
from the tip with `build-sunrpc.sh`: F1BC with the recycle, its exports
the same) beside nfsd FDC9.  [ab-recycle.sh](ab-recycle.sh): t2-r1483
at 0, r1484 at 1024, r1485 at 0, r1486 at 1024, each through round
175's `profile-place.sh` at settled-iops; then the WRITE pass (r1487)
and the READ pass (r1488) at 1024, the READ pass because the 1 MiB
reads are where reuse lost before.  1024 pages a CPU: each nfsd CPU
turns over about 150 k pages a second; at most 48 x 1024 x 16 KiB =
768 MiB held.
