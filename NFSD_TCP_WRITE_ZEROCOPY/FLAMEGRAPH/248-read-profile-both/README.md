# Round 248: a READ pass profiled on both hosts, the client first

## Why

Mike, 2 December: "do a new READ profile on both server and client to
pick next round.  But given how much the server has improved, it would
seem that the client is overdue to keep pace by reducing its cpu usage
per READ?"  Since round 239's profile, the server has gained
sunrpc FEAD (round 241's prefetch, -1.6 us) and GSO 256 KiB (round
247: -8.5 us on nfsd's CPUs and -6.2 on the rings').  It is now
about 68 k cycles a READ on nfsd's CPUs and 49 k on the rings' at
2.0 GHz, 59 us in all.  The client is 541 to 567 k cycles a READ at
3.6 GHz, about 150 us, of it 157 to 187 k in `idle=poll`'s loop
(rounds 245 to 247).

## What it runs

One READ pass, t2-r2109, through `xeu-rig/prof-read.sh` at the
settled setting: counted cycles on both hosts (round 245), the
client's stages by `161-client-cost/cstages.awk`, leaves and flame
graphs.  The client's largest costs are set against the client rounds
before (161, 186, 207 to 211, 226 to 228, 232 to 234) before a round
is proposed.

## Results (2 December, 13:39 to 13:46)

**t2-r2109: PASS, 83.32 GB/s**, drives a 10.3 to 10.4, b 10.4 to 10.5
GB/s each (round 104's frame: the drives read 104.58 with local fio,
the ports send 98.31 with iperf3), no new kernel warning.  The check:
server nfsd CPUs 47.74 + 23.41 = 71.15 / 71.28 k cycles a READ, rings
38.02 + 12.48 = 50.50 / 50.46; client 382.97 + 158.99 = 541.96 /
541.69.

**Server: 42.88 us a READ staged (nfsd CPUs 23.87, rings 19.01), 61 us
with the interrupts on idle CPUs.  Client: 106.38 us a READ staged**
(383 k cycles at 3.6 GHz; its `idle=poll` loop apart), 2.5 times the
server's.  Of the client's, kworkers (the receive) 80.12, idle CPUs'
interrupts 5.03, fio 1.74, the rest 19.49.

| client stage | us a READ | share |
|---|---|---|
| TCP/IP receive | 51.35 | 48% |
| NFS client | 21.77 | 20% |
| NIC driver (mlx5) | 8.84 | 8% |
| scheduler, wakeups | 5.60 | 5% |
| sunrpc client | 5.12 | 5% |
| skb and page free | 4.64 | 4% |
| the rest | 9.06 | 9% |

| client leaf | us a READ | what |
|---|---|---|
| `memcpy` | **37.23 (35%)** | the copy of a reply's payload from the skbs into fio's pages, in the receive kworker |
| `nfs_page_create` + `_from_page`, `nfs_clear_request`, `nfs_release_request`, `nfs_direct_read_completion`, the page group's lock, unlock, sync and destroy, the open and lock contexts' puts | about 13.7 | one `nfs_page` for each 4 KiB page of a 256 KiB READ: 64 a READ |
| `check_heap_object`, `__check_object_size`, `__virt_addr_valid` | 2.50 | hardened usercopy's checks on each copy (`CONFIG_HARDENED_USERCOPY_DEFAULT_ON`) |
| `napi_pp_put_page`, `sock_rfree`, `mlx5e_add_skb_shared_info_frag` | 6.06 | the receive skbs' pages |
| `_raw_spin_lock` + slowpath | 3.83 | |

## The client, against earlier rounds

Most rounds that cut the client's CPU measured 4 KiB IOPS (131, 132,
138, 140, 145, 162 to 164, 208, 211, 212, 226 to 228).  At 256 KiB:
rounds 107 (io_uring with registered buffers, kept), 199 (the client's
RX rings 1024 to 256: 118.7 to 98.6 us a READ, `memcpy` 51.9 to about
36, settled), 202 (the client's ACKs, nothing to cut) and 233 to 235
(profiles only).  Every round since 186 has named `memcpy` as the
largest cost and left it.

- **The copy in the receive softirq, while DDIO still has the data in
  the LLC.**  Proposed in `NVIDIA_DDP_RPC_NFS.md` ("Within reach
  without any of this", with step 3: measure the prize first) and in
  round 186; never run.  `memcpy` is 37.2 us for 256 KiB, about 7 GB/s
  a core: a copy from DRAM.  From the LLC it would be several times
  faster.  Round 212's `->read_sock` receive (4 KiB, dropped) still
  ran in the kworker.
- **Fewer `nfs_page`s a READ:** about 13.7 us for 64 requests.
  Rounds 136, 186, 227, 233 and 234 named it, but no round changed
  code there.  fio's registered buffers are 4 KiB pages (THP
  `madvise`, `AnonHugePages` 0), so per-folio requests alone would not
  shrink it.  It would take a direct-read path that keeps a READ's
  pages as one bvec instead of an `nfs_page` each.
- **Hardened usercopy**, 2.5 us: a boot option (`hardened_usercopy=off`)
  or a networking change, not a sunrpc one.  Small, and a security
  setting.
