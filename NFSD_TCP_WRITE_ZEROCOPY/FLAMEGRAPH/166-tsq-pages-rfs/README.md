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

### The runs (20 November, 04:13 to 04:34)

| run | arm | IOPS | p99 ms a / b | server µs a READ | client µs | segments out a READ |
|---|---|---|---|---|---|---|
| `t2-r1254` | B, tsq.bt | 3.43 M | 3.29 / 3.95 | 15.11 | 11.20 | 0.756 |
| `t2-r1255` | N, tsq.bt | 3.30 M | 3.23 / 3.29 | 15.52 | 11.49 | 0.730 |
| `t2-r1256` | B | 3.49 M | 3.19 / 3.13 | 14.85 | 11.14 | 0.750 |
| `t2-r1257` | N | 3.48 M | 3.13 / 3.13 | 14.53 | 11.17 | 0.709 |
| `t2-r1258` | N | 3.51 M | 3.10 / 3.16 | 14.40 | 11.08 | 0.702 |
| `t2-r1259` | B | 3.45 M | 3.52 / 4.23 | 14.84 | 10.99 | 0.753 |

tsq.bt over 2 s on t2-r1254 (B): TSQ's own limit throttled 16 sends
against 4.65 M checks, while `tcp_tsq_handler` sent 2.24 M times on
the ring CPUs (from 1.09 M `tcp_tsq_workfn` runs), about 0.33 a READ.
On t2-r1255 (N) it never ran.  So TSQ's work on the rings is all
autocorking's, and `tcp_limit_output_bytes` has nothing to do with it.

**Reading:** the bpftrace runs cost the server their probes (both arms
slower; not counted).  On the four plain runs autocorking off takes
0.38 µs less of the server's CPU a READ (14.47 against 14.85), at the
same or slightly higher IOPS, with no worse p99, and 5% fewer segments
out (0.71 against 0.75): a corked reply sent later from the ring's CPU
sometimes goes out on its own after all.  A candidate for
`settled-iops.sh` (IOPS only), Mike's to decide; not changed.

## (b) The READ reply's page kept: `ab-copy.sh`

Two code commits at the tip: `84ea4c641133b` ("SUNRPC: Keep a reply
page that only the request holds": `svc_rqst_release_pages()` leaves a
page that no page cache, LRU, page_pool or skb holds in its slot, and
`alloc_pages_bulk()` skips filled slots) and `ec2a41be666d1` ("SUNRPC:
Copy a small TCP reply rather than splicing it": a reply of at most
`sunrpc.svc_tcp_send_copy_max` bytes, default 0, is sent without
`MSG_SPLICE_PAGES`).  The stack is built with `build-svcstack.sh`
(sunrpc `28E930BEC43BDB924DD2FB9`) and swapped in; B is copy_max 0,
C 8192 (a 4 KiB READ's reply, about 4.2 KB, copied), B C C B, then the
two passes at C.
