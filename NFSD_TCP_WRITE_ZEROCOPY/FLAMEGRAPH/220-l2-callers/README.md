# FLAMEGRAPH round 220: fast and slow with call graphs

Mike, 30 November: "yes, run fast and slow with call graphs".  Round
215's samples showed about one refill a READ more in each of nfsd's top
functions in a slow run, and lock words among them; this names the
callers.

[callers220.sh](callers220.sh): settled-iops.sh runs of nfs4k.sh at
iodepth 96 until a fast and a slow run are both caught, each with 8 s
from the load's eighth second of `perf record -g -e l2d_cache_refill -c
50000 -C 8-55`; [lockcallers220.sh](lockcallers220.sh) sums the samples
by function and, for the lock functions, by caller (with
`--no-inline`: the first pass named only inlined leaves).  Server build
553 (sunrpc 4DC9), client build 554.

## Results (30 November, 01:07 to 01:20)

| run | IOPS | server us a READ | client us a READ | nfsd L2 refills a READ (sampled) | state |
|---|---|---|---|---|---|
| `t2-r1962` | 4.43 M | 11.56 | 9.53 | 305.6 | slow, kept |
| `t2-r1963` | 4.46 M | 11.62 | 9.58 | 302.7 | slow |
| `t2-r1964` | 4.43 M | 11.70 | 9.53 | 303.8 | slow |
| `t2-r1965` | 4.59 M | 10.88 | 9.41 | 234.3 | fast, kept |

Refills a READ by function (and caller), fast t2-r1965 against slow
t2-r1962:

| function | fast | slow |
|---|---|---|
| `nfsd_fh_borrow` | 13.34 | 13.93 |
| `xfs_iext_lookup_extent` | 6.76 | 7.54 |
| `nfsd_set_fh_dentry` | 4.26 | 4.99 |
| `down_read_trylock` <- `xfs_ilock_nowait` | 3.85 | 4.77 |
| `__up_read` <- `xfs_iunlock` | 3.61 | 4.51 |
| `svc_reply_recycle_take` | 4.00 | 4.64 |
| `nfsd_exp_borrow` | 3.36 | 4.30 |
| `__tcp_transmit_skb` | 2.60 | 3.81 |
| `_raw_spin_lock` <- `__dev_xmit_skb` | 2.79 | 3.36 |
| `_raw_spin_unlock_irq` <- `worker_thread` | 1.86 | 3.32 |
| `xdr_inline_decode` | 2.58 | 3.14 |
| `svc_process_common` | 4.99 | 4.31 |

**No lock and no function holds the difference**: the 71 refills a
READ are spread a refill or less over every function nfsd runs, the
callers of the lock words included (the inode's lock, the qdisc's,
the workqueue's).  So what the slow state loses is not one structure
shared between CPUs (round 215: lines forwarded from other cores are
the same in both) but much of the working set of every call, each
call's own state, as if each call ran on lines last used elsewhere.
That is what round 223 found: a rqst taken from another CPU's list.
