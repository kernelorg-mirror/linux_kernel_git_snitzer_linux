# Round 236: a READ pass profiled on server 558 and client 559

## Why

Mike, 1 December: "run a READ pass with profiling so we might see if
there is something new worth fixing in a new round".  Round 232: the
server on build 558 (rebased onto 7.3-stable v7.3.7, the same source
as the client's 559) reads as 553 did, six passes at a mean of 79.94
GB/s against 79.91, none at the mark of 81.0, the drives in their slow
state (about 9.7 to 10.3 GB/s each).  WRITE and IOPS held.

What was looked up first: the last server profile of a READ pass is
round 200's t2-r1724 (26 November, build 546 with its `updates/`
stack, 81.65 GB/s): 120.81 us of server CPU a READ (a READ is 256
KiB), TCP/IP send 25.97, softirq (other) 17.39, TCP/IP receive 11.54,
xeu 10.73, skb and page free 9.38, block and NVMe 8.93, sunrpc 8.35.
The server profiles since (rounds 213 to 215, t2-r1912 to r1916) are
IOPS runs, not comparable.  The last client profile of a READ pass is
round 233's t2-r2030 (client 559, server 553, 80.52 GB/s): 106.93 us
a READ, TCP/IP receive 50.94 (`memcpy` 36.91), the NFS client 22.24,
mlx5 9.14; no new outlier against 545's t2-r1725.

## What it runs

[prof236.sh](prof236.sh): one READ pass at `RUNTIME=55` and, from the
load's 25th second, 8 s of `perf record -a -g` at 999 Hz on both hosts
at once, each with its READs counted: the server's charged to stages
by round 160's `stages.awk` (nfsd's CPUs and the rings'), the client's
by round 161's `cstages.awk`, leaves and flame graphs for each.  Both
data files in `/dev/shm`, not on root (4.5 GB free).  Profiling both
at once costs the pass a little, so its rate is not a READ pass of
record.

What to look for: a stage or leaf on the server that is new against
t2-r1724, or has grown, beside the client's against t2-r2030; and
where the time goes with the drives the limit.
