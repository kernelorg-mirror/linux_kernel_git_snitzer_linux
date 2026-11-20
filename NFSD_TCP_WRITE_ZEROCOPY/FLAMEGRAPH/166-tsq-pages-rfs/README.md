# Round 166: TSQ, the reply's pages and the RFS hand-off

Mike, 20 November: "I would like us to do 1 - 3 of What stands out",
then "so a, b and c items and anything else that is associated with
items 1, 2 and 3", of round 165's network profile (t2-r1253).

## What round 165's samples say, read again

- **Item 2, freeing skbs and pages, is the reply's data page, not
  received pages.**  The pages that go back to the page allocator
  (`get_pfnblock_migratetype` under `free_frozen_pages`) are freed by
  `skb_release_data` < `skb_attempt_defer_free_tx` <
  `tcp_clean_rtx_queue` < `tcp_ack`: the ACK of a reply drops the last
  reference on its data page.  nfsd reads with O_DIRECT into
  `rq_pages` (`nfsd_direct_read`), the reply splices that page into the
  skb, `svc_rqst_release_pages` lets go of it after the send, and
  `svc_alloc_arg` allocates a new one for the next call: one page
  allocated and freed a READ.  In µs a READ (scaled as round 165):
  the acknowledged reply skbs' release 0.40, of it the pages to the
  allocator 0.17; `svc_alloc_arg` 0.27, of it `alloc_pages_bulk`
  0.16; `svc_rqst_release_pages` 0.08.
- **Item 3, TSQ, is mostly autocorking.**  A 4 KiB reply is below the
  socket's size goal while earlier replies wait for their ACKs and the
  last skb is not yet completed by the card, so `tcp_push` corks it
  and sets `TSQ_THROTTLED` (0.21 autocorks a READ, round 152): it goes
  out when `tcp_wfree` on the ring's CPU queues `tcp_tsq_workfn`,
  which then takes the socket's lock against the rtc work item.

## (a) Autocorking off, and TSQ counted: `ab-cork.sh`

B: `net.ipv4.tcp_autocorking` 1 (settled); N: 0, through
`EXP_SYSCTL` on the IOPS setting only.  Each run is round 151's
`packets.sh`; on the first two, 2 s of `tsq.bt` from the load's 19th
second (after the mpstat window): TSQ throttles, `tcp_push` calls,
and `tcp_tsq_handler` calls on ring and nfsd CPUs.
