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
