# Round 233: the client's profile in a READ pass on build 559

## Why

Round 232: on client build 559 (the gitlab build rebased onto upstream
7.3-stable v7.3.7, with the NFS client updates merged) the READ pass
reads a mean 80.04 GB/s over six passes against 554's 81.75 over
seven, and a trimmed pass did not help (t2-r2028, 79.16).  WRITE and
IOPS held.  Mike, 1 December: "I think we need to assume there is a
performance regression in the flurry of changes from the rebase to
v7.3.7 and the merging of NFS client updates.  So let's do a profile
run to see if perf is reporting a new outlier that the 554 didn't
show".

What was looked up first: **no READ-pass profile of the client on 554
exists.**  Rounds 207, 213 and 226 profiled 554's client (and 545's)
under IOPS, not a READ pass.  The last READ-pass profile of the client
is round 200's t2-r1725 (26 November, build 545 with its `updates/`
stack, 81.65 GB/s, each drive 10.2 to 10.3): 103.73 us of client CPU a
READ (a READ is 256 KiB here), TCP/IP receive 49.40 (47.6%, `memcpy`
in it), NFS client 21.83, mlx5 8.41, scheduler 5.71, sunrpc client
5.08, skb and page free 4.53, TCP/IP send 2.48.  That is the
reference; a new frame or stage on 559 is what to look for, and a
like-for-like 554 profile needs the client booted back to 554 (Mike's
call).

## What it runs

[cprof233.sh](cprof233.sh): round 200's client step unchanged, twice:
a READ pass at `RUNTIME=55` and, from the load's 25th second, 8 s of
`perf record -a -g` at 999 Hz on the client with its READs counted,
charged to stages by round 161's `cstages.awk`, leaves by command
(`cleaf-*.txt`) and a flame graph (`client.svg`).  It runs after
round 232's four untrimmed passes.

## Results

**t2-r2030: RERUN, 80.52 GB/s**, no new kernel warning, drives a 10.0
to 10.1, b 10.1 to 10.2 GB/s each.  2.45 M READs in the 8 s sampled,
**106.93 us of client CPU a READ** against t2-r1725's 103.73 (+3.1%):

| stage | t2-r1725 (545) | t2-r2030 (559) | change |
|---|---|---|---|
| TCP/IP receive | 49.40 | 50.94 | +1.54 |
| NFS client | 21.83 | 22.24 | +0.41 |
| NIC driver (mlx5) | 8.41 | 9.14 | +0.73 |
| scheduler, wakeups | 5.71 | 5.71 | 0 |
| sunrpc client | 5.08 | 5.24 | +0.16 |
| skb and page free | 4.53 | 4.50 | -0.03 |
| TCP/IP send | 2.48 | 2.25 | -0.23 |
| IRQ, IPI, timer | 1.05 | 1.29 | +0.24 |
| softirq (other) | 0.95 | 1.17 | +0.22 |

**No new outlier.**  The top 60 leaves are the same functions in nearly
the same order: `memcpy` 36.91 us (34.5%) against 35.79 (34.5%),
`nfs_page_create` 3.48 against 3.45, and so on.  The three leaves that
look new in the top 60 (`mlx5_eq_comp_int`, `mlx5e_consume_skb`,
`__schedule`) are in t2-r1725's samples at 0.22 to 0.23% too, just
below its cutoff.  The rises are spread: `memcpy` +1.12,
`mlx5e_add_skb_shared_info_frag` +0.42 (1.37 to 1.80), `sock_rfree`
+0.30, `nfs_direct_read_completion` +0.24, `nfs_page_create_from_page`
+0.21.  With the client 63% busy, 3% more of its CPU a READ does not
by itself set the rate.
