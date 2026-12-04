# Round 172: the server's TCP send of a READ's reply

Mike, 20 November: "go with option 3, the server's TCP send".

Round 171's server profile (`t2-r1283`) put 2.57 µs a READ (raw)
under the reply's `tcp_sendmsg`, from `svc_rtc_drain_sends()`:

| part | raw µs a READ |
|---|---|
| `tcp_write_xmit` → `__tcp_transmit_skb` (IP 0.97, of it qdisc and driver 0.57) | 1.14 |
| `tcp_write_xmit`'s own: new data sent and RTO 0.13, loss probe 0.06, clock 0.07, **an skb alloc and `skb_split` (`tso_fragment`) 0.07+** | 0.48 |
| `skb_splice_from_iter` (the reply's pages) | 0.26 |
| `release_sock`: the backlog's ACKs, sends pushed from them | 0.23 |
| `tcp_send_mss`, the send's skb alloc | 0.15 |

The qdisc was tried in round 135 (`pfifo_fast` saved nothing).  The
lead here: with a 7792-byte MTU a 4 KiB reply fits one segment, so a
split means skbs holding more than one reply, cut at a window.

## Counting the sends

`count-sends.sh 1285`: one IOPS run with `sends.bt` (bpftrace) for
8 s from the load's eighth second, on port 2049's sockets: sends,
transmits and their lengths, `tcp_write_xmit` calls, splits and where
they cut, the driver's xmits, and the READs in the window.

## The count (`t2-r1285`, 20 November, 18:49)

3.04 M IOPS under bpftrace (ports 1.51 / 1.53 M), no new kernel
warning.  In sends.bt's 8 s, on port 2049's sockets:

| | count | a reply |
|---|---|---|
| sends (`tcp_sendmsg_locked`), all 4 to 8 KiB | 29.13 M | 1 |
| `tcp_write_xmit` | 34.48 M | 1.18 |
| transmits (`__tcp_transmit_skb`) | 21.12 M | 0.725 |
| of them 4 to 8 KiB | 16.74 M | 0.575 |
| of them 512 B to 4 KiB | 4.27 M | 0.147 |
| splits (`skb_split`), 8 to 16 KiB cut below 8 KiB | 9.77 M | 0.335 |

- `svc_rtc_send_more` (Y for IOPS since round 120) sends a reply with
  more behind it with `MSG_MORE`.  Two 4.2 KiB replies are 8.4 KiB,
  past the 7740-byte MSS: TCP sends the full MSS at once, cuts off the
  700-byte tail (`tso_fragment`) and holds it for the next reply.  So
  replies leave packed, one MSS a transmit at most: 0.725 transmits a
  reply against 1.1 without (round 120).
- `MSG_MORE` holds back only a tail shorter than an MSS, so no
  transmit carries more than one MSS: TSO (on, 64 KiB, 256 segments)
  is never used for READ replies.
- The split costs little (`tcp_stream_alloc_skb` and `skb_split`
  under `tcp_write_xmit`, 0.11 µs raw a READ).  A transmit costs a
  lot: `__tcp_transmit_skb` is 1.77 µs raw a READ for 0.725 of them,
  about 2.0 µs a skb scaled (IP, qdisc, driver), and each skb is
  completed and freed again on the ring CPU (TX completion 0.91 µs a
  READ).
- The rtc's drain sends 1.95 replies a pass (`rtc_stats` since boot:
  344.8 M sends in 177.0 M batches).

## The change: one sendmsg a drain pass

Mike, 20 November: "yes, write it and run the A/B".

- `f77381d3d4b47` ("SUNRPC: Send an rtc drain's replies in one
  sendmsg", code): an optional `->xpo_sendto_batch`; the drain hands
  it each pass's replies (at most `SVC_RTC_SEND_BUDGET`, 8), and TCP's
  writes their records with one `sock_sendmsg()` over `sk_bvec`, with
  `MSG_MORE` as `svc_tcp_sendmsg()` decides it for the last.  A reply
  with region pages or under kTLS, or past what `sk_bvec` holds, is
  sent on its own as before; a short send closes the connection and
  fails the replies not wholly sent.
- `9a6f06f62a5f8` (`DROP:`): `sunrpc.svc_rtc_send_batch_ab`, default Y.
- `aa2a02abf7a4e` (code; Mike: "are you adding checks to ensure that
  region pool users cannot use this mechanism?"): a reply holding
  region pages at all, used or not, stays out of the batch, and each
  reply's receive context (a WRITE's loaned pages) is released before
  its reply is looked at, as `svc_tcp_sendto_locked()` does.
- The stack, `build-svcstack.sh` (`struct svc_xprt_ops` grew), in
  `/dev/shm/zc-svcstack-batch`: sunrpc `A7A7FCD04C94BE4314C888B`, nfsd
  `B427594DB28D068BB4E37C5`; no warning but the compiler's version.

`ab-batch.sh`: the stack swapped into build 545's `updates/` (empty
before), then B (N) against X (Y), B X B X B X, `t2-r1286` to r1291;
`count-sends.sh` at X, `t2-r1292`; the WRITE and READ passes at X,
`t2-r1293` and r1294.

`ab-batch2.sh` (Mike: "yes, run a second B/X set after the passes"):
on the same stack, X B X B X B, `t2-r1295` to r1300, after
`ab-batch.sh` ends.

## Trond's idea: eliding `flush_dcache_page()` / `flush_dcache_folio()`

Mike, 20 November: "For IO (either READ or WRITE) that is able to be
serviced to/from the L3 cache; is it possible for use to elide
flush_dcache_page and flush_dcache_folio".  What it costs on tardis2,
from round 171's server profile (`t2-r1283`):

- **arm64 does no cache maintenance in it.**  `flush_dcache_folio()`
  (`arch/arm64/mm/flush.c`) tests `PG_dcache_clean` and clears it; the
  clean it defers runs in `__sync_icache_dcache()` only when the page
  is mapped executable to user space, and tardis2's CPUs report DIC and
  IDC at boot ("Instruction cache invalidation not required", "Data
  cache clean to the PoU not required"), so even that is nearly free.
  Where the data sits (L3 or DRAM) does not change what it does.  The
  client is x86, where both are empty stubs.
- **Its cost: 0.065 µs raw a READ (about 0.05 scaled, 0.4%), all from
  `svc_tcp_flush_pages()`** in `svc_tcp_recvfrom`, one
  `flush_dcache_page()` a received page of the call (one for a READ's).
  Those are sunrpc's own `rq_pages`, never in the page cache and never
  mapped to user space, so the bit cleared is never read.  Too small
  for an A/B to show.
- **DMA cache maintenance is nil:** no samples in
  `arch_sync_dma_for_cpu`, `arch_sync_dma_for_device` or
  `dcache_inval_poc` on either set of CPUs; the NIC and the drives are
  coherent (the IOMMU translates, lazy invalidation).

On arm64 (Mike: "does it have D-cache aliasing?"): no, data caches
behave as PIPT by the architecture; the bit is only for I/D coherence,
and with IDC and DIC `caches_clean_inval_pou` is patched to `dsb
ishst` and `isb` (`arch/arm64/mm/cache.S`).  So skipping it on
tardis2 loses at most those two barriers at an executable mapping, and
nothing for `rq_pages`.

## The A/B (20 November, 19:47 to 20:40)

Stack sunrpc `A7A7FCD04C94BE4314C888B`, nfsd `B427594DB28D068BB4E37C5`;
B is `svc_rtc_send_batch_ab` N (each reply its own sendmsg, as build
545), X is Y.  No run added a kernel warning or an `rpc-srv/tcp`
notice.

| run | arm | IOPS | a / b M | p99 ms a / b | server µs a READ | client µs |
|---|---|---|---|---|---|---|
| `t2-r1286` | B | 3.43 M | 1.74 / 1.69 | 3.06 / 3.46 | 14.55 | 10.78 |
| `t2-r1287` | X | 3.70 M | 1.88 / 1.82 | 2.90 / 3.03 | 13.49 | 10.51 |
| `t2-r1288` | B | 3.47 M | 1.74 / 1.72 | 3.16 / 3.26 | 14.39 | 10.79 |
| `t2-r1289` | X | 3.40 M | 1.73 / 1.67 | 3.65 / 3.72 | 14.68 | 10.73 |
| `t2-r1290` | B | 3.44 M | 1.74 / 1.70 | 3.03 / 3.10 | 14.70 | 10.74 |
| `t2-r1291` | X | 3.72 M | 1.86 / 1.86 | 3.13 / 2.87 | 13.25 | 10.45 |
| `t2-r1295` | X | 3.59 M | 1.84 / 1.74 | 3.13 / 3.06 | 13.55 | 10.56 |
| `t2-r1296` | B | 3.44 M | 1.72 / 1.72 | 3.03 / 3.10 | 14.51 | 10.74 |
| `t2-r1297` | X | 3.71 M | 1.86 / 1.85 | 2.90 / 2.97 | 13.63 | 10.48 |
| `t2-r1298` | B | 3.45 M | 1.72 / 1.73 | 2.97 / 3.33 | 14.47 | 10.85 |
| `t2-r1299` | X | 3.41 M | 1.61 / 1.80 | 3.29 / 3.10 | 14.64 | 10.70 |
| `t2-r1300` | B | 3.47 M | 1.72 / 1.75 | 3.13 / 3.06 | 14.39 | 10.79 |

- **B, six runs: 3.43 to 3.47 M (mean 3.45), 14.39 to 14.70 µs (mean
  14.50).**
- **X, six runs: four at 3.59 to 3.72 M and 13.25 to 13.63 µs, two
  (`t2-r1289`, r1299) at 3.40 and 3.41 M and 14.64 to 14.68 µs, B's
  figures; mean 3.59 M (+4.0%) at 13.87 µs (-0.63).**  The four are
  above every run on this rig before (3.59 M was the best).
- X's slow pair is not explained yet: each set has one, and their
  server CPU a READ is B's.
- **The count at X (`t2-r1292`, 3.58 M under bpftrace, against B's
  3.04 M in `t2-r1285`)**: 0.31 sendmsgs a reply (about 3.3 replies
  each), **0.40 transmits a reply against 0.725**, 0.10 splits against
  0.335; 3.85 M transmits of 16 to 32 KiB, none in B.
- **Passes at X:** WRITE `t2-r1293` 77.87 GB/s, PASS, no drive stepped
  down; READ `t2-r1294` 82.81 GB/s, PASS; no new kernel warning.

Against fio and iperf3 (round 104's frame): the READ pass's 82.81 is
79% of the drives' 104.58 GB/s and 84% of the wire's 98.31.  The
stack stays in build 545's `updates/` with the switch at Y until Mike
decides.

## Kept; chasing X's slow runs

Mike, 20 November: "yes, keep X and chase the slow X runs".  The stack
stays in build 545's `updates/` with the switch at Y.

What the runs on disk say about `t2-r1289` and r1299: nothing that
sets them apart.  nfsd's CPUs read 98 to 99% busy in every run (the
work items spin), so "server µs a READ" there is the IOPS inverted;
ring drops (0 to 4008), each connection's cwnd and ssthresh (all 96
have had a reduction, in every run) and retransmits (0 or 1) are the
same in fast and slow runs; fio reports each port as one group.

`slow-x.sh`: six more runs at X, `t2-r1301` to r1306, each with the
deltas of `rtc_stats` (replies a drain pass, the send bound's
`send_nospace`, budget exhausted), `nstat` and the ports' packet
counts.

### `slow-x.sh` (20 November, 20:45 to 21:08)

| run | IOPS | a / b M | replies a pass | budget exhausted | send bound (`send_nospace`) | server µs a READ |
|---|---|---|---|---|---|---|
| `t2-r1301` | 3.63 M | 1.87 / 1.77 | 2.71 | 1.07 M | 0 | 13.75 |
| **`t2-r1302`** | **3.41 M** | **1.64** / 1.77 | **2.27** | 0.53 M | 0 | 14.64 |
| `t2-r1303` | 3.63 M | 1.86 / 1.77 | 2.99 | 0.61 M | 0 | 13.75 |
| `t2-r1304` | 3.58 M | 1.75 / 1.84 | 2.60 | 0.61 M | 0 | 13.94 |
| `t2-r1305` | 3.73 M | 1.87 / 1.86 | 3.08 | 0.83 M | 0 | 13.38 |
| `t2-r1306` | 3.62 M | 1.75 / 1.87 | 2.95 | 0.99 M | 0 | 13.61 |

No new kernel warning; the audit after reads the settled setting.

- One slow run in six; over the eighteen X runs, three slow (17%).
- **A slow run is one port slow** (`t2-r1302` and r1299 port a at 1.64
  and 1.61 M; `t2-r1289` both ports lower), with smaller batches on
  it (2.27 replies a pass against 2.60 to 3.08).  The smaller batches
  follow from a lower rate; they do not show batching failing.
- **Not the cause, the same in fast and slow runs:** the send bound
  (`send_full`, `send_nospace` 0 in every run), the rtc's fallbacks
  and diverts, its rebalances (6 to 9), the ring CPUs (one of the 16
  at 36 to 66% in every run, the others 3 to 25%), the ring shares
  (22 to 28%), the client's CPUs (88 to 90% busy on average in every
  run; fewer above 90% in a slow one, the effect of less work), ring
  drops, cwnd and retransmits (above).
- The connections are made again for each run, so `ss-server.txt` of
  two runs cannot be set against each other.  Next: two snapshots of
  every connection inside a run, at the window's start and end, for
  each connection's rate, carried in round 173's runs.
