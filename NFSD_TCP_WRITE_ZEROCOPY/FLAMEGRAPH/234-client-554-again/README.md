# Round 234: the client back on 554, against today's drives

## Why

Rounds 232 and 233: on client build 559 the READ pass reads a mean
79.90 GB/s over eight passes (one at 81.0 or more) against 554's 81.75
over seven on 30 November, while the client's profile shows no new
outlier and its CPU a READ does not follow the rate.  The drives'
state may have moved between the two days as well as the client.
Mike, 1 December: "reboot the client into 554 (with its updates/ which
should already be in place) and run 2 regular READ passes and 2
profile passes".

The client boots 554 (`7.3.3-16.hs.554.canary.el9.x86_64`) once
(`grub2-reboot`; 559 stays its default).  554's `updates/` is empty,
as when it was settled (round 213) and when t2-r2006 to r2012 ran: its
own NFS client stack.  `settled.sh` holds the client to 559, so the
runs pass `EXP_CLI_KERNEL=7.3.3-16.hs.554.canary.el9.x86_64`.

## What it runs

Round 232's `read232.sh` twice, then round 233's `cprof233.sh` (two
READ passes with the client's profile, as t2-r2030 and r2031), each
with that `EXP_CLI_KERNEL`.

## What would decide it

- 554 reads about 80 today too: the drives' state moved, and 559 is
  cleared.
- 554 reads 81.5 or more: 559 costs READs, and the 554 profiles are
  the like-for-like reference for 559's.

## Results

The client came back on 554 at 18:41 (sunrpc `4DC92C60011BA8F7805BA28`,
554's own, `updates/` empty); both ports answer; the audit at rest with
`EXP_CLI_KERNEL` read the settled setting.

| run | client | READ GB/s | drives a / b, GB/s each | client busy |
|---|---|---|---|---|
| `t2-r2032` | 554 | **79.29**, FAIL | 9.9 to 10.0 / 10.0 to 10.1 | 62.5% |
| `t2-r2033` | 554 | **79.85**, FAIL | 9.9 to 10.0 / 10.0 to 10.2 | 62.9% |

**Profiled pass t2-r2034 on 554: RERUN, 80.14 GB/s**, no new kernel
warning, drives a 9.9 to 10.0, b 10.0 to 10.1.  2.46 M READs in the
8 s sampled, **105.12 us of client CPU a READ**, against 559's 106.93
and 106.77 (t2-r2030, r2031): 559 costs about 1.7 us (1.6%) more.

| stage | 554, t2-r2034 | 559, mean of t2-r2030 and r2031 | change |
|---|---|---|---|
| TCP/IP receive | 50.21 | 51.11 | +0.90 |
| NFS client | 21.46 | 22.13 | +0.67 |
| NIC driver (mlx5) | 9.20 | 9.07 | -0.12 |
| scheduler, wakeups | 5.60 | 5.70 | +0.10 |
| sunrpc client | 5.13 | 5.20 | +0.07 |

**The one leaf 559 really changed: `nfs_direct_read_completion`**,
0.69% of the client's samples on 554 against 1.38 and 1.34% on 559
(0.73 against 1.45 us a READ), twice as costly.  Next,
`nfs_page_create_from_page` 0.91 against 1.19 and `memcpy` 36.24
against 37.06.  (`nfs_coalesce_size` and `gro_list_prepare`, which look
new in 559's top 60, are in 554's samples at the same share.)

**Profiled pass t2-r2035 on 554: RERUN, 80.90 GB/s**, no new kernel
warning, drives a 9.7 to 9.8, b 10.3 to 10.5, the host at the settled
setting after (with `EXP_CLI_KERNEL`).  2.45 M READs in the 8 s
sampled, **103.43 us of client CPU a READ**; `nfs_direct_read_completion`
0.687% of the samples, as t2-r2034's 0.689%.

## What round 234 found

**554 reads the same as 559 today:** 79.29, 79.85, 80.14 and 80.90
(t2-r2032 to r2035), mean 80.05, none at 81.0, against 559's eight at
a mean 79.90.  The drives sit in the same slow state on both, and the
client is 62.5 to 64.9% busy on both.  So 554's 81.75 of 30 November
was the drives' state that day, not the client: **559 does not cost
the READ pass**, and the READ pass as it stands today reads about 80
whichever client.  Why the drives' state moved between 30 November
and today is not known; the local read (round 232, 104.7 GB/s) shows
nothing wrong with them alone.

**559 does cost the client's CPU a little more**, measured like for
like:

| stage, us a READ | 554 (t2-r2034, r2035) | 559 (t2-r2030, r2031) | change |
|---|---|---|---|
| all | 105.12, 103.43 (mean 104.28) | 106.93, 106.77 (mean 106.85) | +2.57 (+2.5%) |
| TCP/IP receive | 49.89 | 51.11 | +1.22 |
| NFS client | 21.05 | 22.13 | +1.08 |
| sunrpc client | 5.09 | 5.20 | +0.10 |
| NIC driver (mlx5) | 9.00 | 9.07 | +0.07 |

Of the NFS client's rise, `nfs_direct_read_completion` doubles (0.69%
of the client's samples on 554 in both passes, 1.34 to 1.38% on 559,
about +0.7 us a READ), then `nfs_page_create_from_page` (+0.3).  It
does not set the READ rate (the client is a third idle), and IOPS held
on 559 (t2-r2022, 4.52 M), but it is the one change to look at in the
NFS client updates merged into 559: what changed in
`nfs_direct_read_completion` between the two builds.

The client is still on 554 (a one-shot boot); its next boot returns to
559, which `settled.sh` holds.

## Why `nfs_direct_read_completion` costs twice as much on 559

Mike, 1 December: "I updated the kernel branch's code to reflect the
code used in the 559 client kernel, please compare against
kernel-7.3/canary.7.3.3-16.hs.553.canary.el10.aarch64+16k branch".
Compared: that branch (`28f39a34547f6`) against `kernel-7.3/canary`
(`93cd6ac4e9e1e`), and the two client builds' installed modules.

- **The function is the same.**  `fs/nfs/direct.c` does not differ.
  `nfs.ko`'s `nfs_direct_read_completion` disassembles to the same
  instructions on 554 and 559, the same calls and inlining
  (`_raw_spin_lock`, `nfs_direct_count_bytes`,
  `nfs_update_delegated_atime`, `set_page_dirty`, `__folio_put`,
  `nfs_release_request`, two tracepoints), only the addresses moved.
  The two kernels' configs differ only in `CONFIG_DRM_AMD_DC_DCE`.
- **No NFS change reaches it.**  The NFS client changes are
  `pagelist.c` (the pNFS mirror and `pg_init` error paths),
  `read.c` (`nfs_read_folio`'s netfs fallback), `inode.c` (delegated
  timestamps; an NFSv3 mount has no delegation) and pNFS, flexfiles,
  NFSv4 and callback code.  `mm.h` and `mm_types.h` change VMA flags,
  `mm/gup.c` the PUD walk and no-MMU path, `lib/iov_iter.c` an empty
  iterator; none is on this path.
- **So its cost is in what it touches, not what it runs.**  Its own
  samples are the loop over a READ's pages: each page's flags
  (`PageCompound`) and refcount (the decrement of `put_page`), the
  `dreq` and the requests' list.  Twice the time on the same code
  means more of those loads and atomics miss, most likely because the
  completion now runs on a CPU further from the one that pinned the
  pages and queued the request (fio's on io_uring with registered
  buffers).
- **The likely source: the scheduler's LLC-aware balancing in
  `kernel/sched/fair.c`** (`can_migrate_llc_task`, `alb_break_llc`,
  `llc_balance`, `record_sg_llc_stats`, `need_active_balance`; 71
  lines), which changes where tasks and kworkers are moved relative to
  the last-level cache.  The client has two sockets.  Not shown: it
  needs the per-instruction profile (`perf annotate`) of the function
  and where the completing kworkers ran against fio, on both kernels;
  round 233's and this round's `perf.data` were deleted after
  `cstages.awk`, and the flame graphs keep no CPU.
