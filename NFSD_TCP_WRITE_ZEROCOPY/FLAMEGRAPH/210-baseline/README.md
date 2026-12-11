# Round 210: where things stand after round 208

Mike, 28 November: "please run a WRITE, READ and IOPS pass (2 each)
with the settled settings.  then collect a profile run for IOPS so we
can pick the next round".  [base-210.sh](base-210.sh), 21:10 to 21:42:
tardis2 on build 553's own modules (sunrpc `4DC92C60011BA8F7805BA28`,
nfsd `547ADA7380725CDB5229F06`, xeu `4FE2E7FF217385CDB5D4BB2`), the
client on its `updates/` stack with round 208's change 1 (nfs
`3CA0F76EBA5CA58A299C280`, sunrpc `3CECD056E5F3BA0A42D7359`).  The
setting audited clean before and after; no run had a new kernel
warning.

## The passes

| run | pass | result |
|---|---|---|
| `t2-r1864` | WRITE | **78.41 GB/s, PASS**, no drive stepped down |
| `t2-r1865` | WRITE | **78.85 GB/s, PASS**, no drive stepped down |
| `t2-r1866` | READ | **80.65 GB/s, PASS** |
| `t2-r1867` | READ | **82.41 GB/s, PASS** |

The READs framed against what works beside NFS (round 104: the drives
read 104.58 GB/s with local fio, the ports send 98.31 with iperf3,
NFS at the settled setting then read 73 at 1.60 bytes of memory a
byte sent):

| run | GB/s | of fio | of iperf3 | DMA | memory GB/s, a byte sent | cache fills | below TCP, Send-Q, not sent, MB a socket | drives' reads in flight |
|---|---|---|---|---|---|---|---|---|
| `t2-r1866` | 80.65 | 77% | 82% | 161.3 | 89.0, 1.10 | 93.1 | 0.09, 0.35, 0.19 | 14.7 |
| `t2-r1867` | 82.41 | 79% | 84% | 164.8 | 98.5, 1.20 | 95.2 | 0.09, 0.41, 0.25 | 13.9 |

## IOPS

| run | IOPS | a / b M | p99 ms a / b | server us a READ | client us a READ | client busy (busiest) |
|---|---|---|---|---|---|---|
| `t2-r1868` | 4.32 M | 2.21 / 2.12 | 2.67 / 2.97 | 11.70 | 10.11 | 91% (97%) |
| `t2-r1869` | 4.33 M | 2.17 / 2.16 | 2.87 / 2.87 | 11.68 | 9.98 | 90% (98%) |
| `t2-r1870`, server profiled | 4.32 M | 2.13 / 2.19 | 2.77 / 2.83 | | | 89% (97%) |
| `t2-r1871`, client profiled | 4.33 M | 2.20 / 2.13 | 2.80 / 2.90 | 11.82 | 10.09 | 91% (95%) |

The client is still the busier host, 90% against the server's 79%.

## The server's profile (`t2-r1870`, round 160's profile.sh)

13.64 us of the server's CPU a READ (nfsd's CPUs 10.81, the rings'
2.84): TCP/IP send 1.91, sunrpc (rtc, dispatch) 1.80, nfsd READ and
XDR 1.56, RPC receive 1.56, block, NVMe and iomap 1.12, XFS 1.06, auth
and creds 0.71, fh_verify, export and DRC 0.55.  The leaves on nfsd's
CPUs: `xfs_iext_lookup_extent` 0.27, `down_read_trylock` 0.23 and
`__up_read` 0.23 (XFS's inode lock, round 175's), `percpu_counter_add_batch`
0.23, `nfsd_fh_borrow` 0.20, `_raw_spin_lock` 0.20.  On the rings':
`handle_softirqs` 0.33, `skb_release_data` 0.28, `xeu_tx_poll` 0.25.

## The client's profile (`t2-r1871`, round 161's profile-client.sh)

10.15 us of the client's CPU a READ (fio 2.56, kworkers 7.18): the
sunrpc client 3.04, the NFS client 1.54, TCP/IP receive 1.14, send
0.94, the scheduler 0.71, mlx5 0.61, the workqueue 0.57.

- **The kworkers' spin locks: `_raw_spin_lock` 0.90 us,
  `native_queued_spin_lock_slowpath` 0.23, `_raw_spin_lock_bh` 0.25,
  `_raw_spin_lock_irqsave` 0.13**, about 1.5 us a READ, the largest
  single thing on the client.  Which locks is not in the leaf list.
- **Round 208's header cost moved, as its README said it might**:
  `nfs_pgheader_init` is gone from fio's leaves and
  `nfs_direct_pgio_init` (its next locked instruction, `get_dreq()`'s
  `atomic_inc()`) is there at 0.178 us, against 0.181 for
  `nfs_pgheader_init` before.  So the cost is the zeroed header's
  stores, not the bit.
- `nfs_fattr_init` 0.236 (the generation counter, round 208's step 2),
  `xprt_switch_array_next_roundrobin` 0.129 (round 149's round-robin
  array), `nfs_file_direct_read` 0.117, `nfs_refresh_inode_locked`
  0.149 on the kworkers.

## What could come next

1. **The client kworkers' spin locks, about 1.5 us a READ.**  First
   find which locks (a profile with callers, `perf report -G` on
   `_raw_spin_lock` and the slowpath), then decide.
2. **The header's cost at its source, 0.18 us on fio's CPU**: the
   header is `kmem_cache_zalloc()`ed whole (about 1 KiB) and its lines
   were last written on another CPU; zero only what a READ needs, or
   reuse a header on the CPU that frees it.
3. **The generation counter, 0.24 us**: needs a design that keeps the
   order (round 208).
4. **The server's XFS inode lock and extent lookup, about 0.7 us**:
   round 175's ground; the server is not the limit now.
