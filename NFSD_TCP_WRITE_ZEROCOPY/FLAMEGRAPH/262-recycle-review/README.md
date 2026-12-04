# Round 262: the reply page recycle, reviewed: no-go

## Why

Mike, 3 December: "yes, start round 262 for the reply page recycle, but
given the past attempts I think you're spinnig your wheels".  Round
261 found TCP's trims are the reply pages' release, sooner; with
`skb_release_data` they cost the rings about 2.2 us a READ (t2-r2189),
and round 240's conclusion named the way to reach them: "the page never
crossing CPUs (the recycle stack fed by the CPU that frees, without the
shrink)".  This round reads what was tried first, and runs nothing
unless the read finds something untried.

## What was tried

| approach | round | what came of it |
|---|---|---|
| reply pages reused through a FIFO on nfsd's releasing CPU, the ring's put a decrement | 178 | **kept**: today's `svc_reply_recycle` (3.77 to 3.80 M IOPS against 3.55 to 3.67) |
| the skb freed on the CPU that built it (`skb_tx_defer_max` 128) | 104, 240 | READs lost 3.4 GB/s (104), then failed by 8.6 (240): the page given back on nfsd's CPU fills its recycle stack faster than it takes, and the shrink costs more than the miss saved |
| skbs holding no page references, a `ubuf_info` a reply whose completion gives the pages back to the sending CPU | 104 (16 November) | READs 62 to 65 GB/s against about 71 (the NIC draining recycled pages more slowly), dropped; it would also break `svc_tcp_sendto_batch()`'s one `sock_sendmsg()` a pass (178) |
| a reply's pages let go when the NIC has sent them (`svc_reply_tx_volatile`) | 205 | took the take away but raised the splice 1.48 us; not kept |
| a small reply copied, its page kept | 166 (b) | +0.7 us, IOPS -4%; dropped |
| the rings on nfsd's CPUs, no RFS hand-off | 166 (c) | +5.4 us, IOPS -30%; dropped |
| the recycled pages prefetched before the take | 241 | **kept**: the take 2.7 to 1.1 us a READ (0.45 counted, round 260) |

## Reading

Round 240's lead, the recycle fed on the CPU that frees, is a version
of the second row: the ring CPU that drops TCP's last reference would
keep the page, and nfsd's CPU, which fills the next reply, would take
it from there, a miss on the same `struct page` line paid at the take
instead of at the put, plus a FIFO shared across CPUs.  What remains on
the rings (`skb_release_data` 1.44, `__pskb_trim_head` 0.72 us a READ)
is TCP letting go of its reference on each frag of each acknowledged
skb.  While TCP holds page references and nfsd's CPU produces the
page, that line crosses; the rows above are every way found to stop
it, and each cost more than it saved or lost READs.  And it is the
rings' CPU, which does not set the READ rate (the mesh, round 256).

**No-go; nothing run.**  The reply page's crossing is settled at round
178's recycle with round 241's prefetch.
