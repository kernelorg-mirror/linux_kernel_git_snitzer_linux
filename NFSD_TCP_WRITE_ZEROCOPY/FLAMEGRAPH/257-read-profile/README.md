# Round 257: a READ pass profiled, to pick the next round

## Why

Mike, 2 December: "run a READ pass with profiling, pick next round".
Since round 248's profile (t2-r2109) the client runs round 255's stack
(H255: O_DIRECT READs batched into one header by RPC, NOWAIT READs from
a bvec batched too), and the rig trims nothing and places every flow
(round 256).  The server is as in round 248: sunrpc FEAD, kmod-xsight
Release 18 (GSO 256 KiB).

## What it runs

`xeu-rig/prof-read.sh` `2179`: one READ pass, counted cycles on both
hosts (round 245), stages, leaves and flame graphs.  The client's stages
now with batching; the server's against round 248's.  Before a round
is proposed, earlier rounds are searched for it (AGENTS.md), and the
proposal says what they found.  The pass's rate is the mesh's luck of
the pass (round 256): the profile is read for CPU a READ.

## Results

**t2-r2179 (2 December, 23:23 to 23:29): PASS, 83.83 GB/s**, drives
10.4 to 10.6 GB/s each, no new kernel warning.  The profile against
perf stat: server nfsd CPUs 47.55 + 22.67 = 70.22 / 70.35 k cycles a
READ, rings 38.74 + 12.29 = 51.03 / 51.02; client 327.39 + 209.82 =
537.21 / 537.00.

| CPU a READ, staged | round 248 (t2-r2109) | round 257 (t2-r2179) |
|---|---|---|
| server, nfsd CPUs + rings | 42.88 us (23.87 + 19.01) | 43.15 us (23.77 + 19.37) |
| client | 106.38 us | **90.94 us** (-15%: rounds 250 and 255) |

The server's largest: TCP/IP send 8.08 us, xeu 5.42 (`xeu_tx_poll`
1.46, `xeu_tx_tso` 1.19), sunrpc 4.06, block/NVMe/iomap 3.48,
`handle_softirqs` self 2.66 on the rings.  The client's: `memcpy` 37.15
(41%), `__iov_iter_get_pages_alloc` 2.45, `napi_pp_put_page` 2.41,
`sock_rfree` 2.17, `nfs_direct_read_completion` 1.64, `eth_get_headlen`
1.54, hardened usercopy (`check_heap_object`, `__virt_addr_valid`,
`__check_object_size`) 2.54.

## Candidates, each looked up

| candidate | us a READ | earlier rounds |
|---|---|---|
| **client: batched READs without a page reference a page** | about 4 (`__iov_iter_get_pages_alloc` 2.45, the put in `nfs_direct_read_completion` 1.64) | none: the hits on pinning are the server's or the client's WRITEs; the batch path is rounds 250 and 255's own |
| client `memcpy` | 37.2 | 212, 249: three ways, none gained; only NIC placement removes it |
| client hardened usercopy | 2.5 | 165, 248: a boot option, a security choice, Mike's |
| client receive pages' free (`napi_pp_put_page`, `sock_rfree`) | 4.6 | every earlier round on them was the server's |
| client `eth_get_headlen` (mlx5's header split) | 1.5 | none |
| server TCP/IP send, xeu TX | 8.1, 4.4 | 104 to 188, 243 (GSO 256 KiB) |
| server `handle_softirqs` self | 2.7 (rings) | 35, 48, 125: work with interrupts off, not placed without pseudo-NMI |

**Proposed: the first.**  The batch path takes a reference on each page
(`iov_iter_get_pages2()`) and puts each at completion.  The ordinary
path extracts its pages (`iov_iter_extract_pages()`): no reference for
a bvec iterator, whose caller keeps the pages (io_uring's registered
buffers stay pinned for the request), and a pin (`FOLL_PIN`) for user
memory, unpinned at completion.  The batch would do the same, the header
saying whether its pages are pinned.  LOCALIO's batch shares the helper.
