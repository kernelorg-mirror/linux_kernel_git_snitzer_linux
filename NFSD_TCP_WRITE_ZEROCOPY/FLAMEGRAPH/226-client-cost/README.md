# FLAMEGRAPH round 226: the client's cost a READ

Mike, 30 November: "you mentioned that the client is now what slows,
should you trace it further to identify what costs enough that we
aren't able to consistently get over 4.5M?", then "yes, start round 226
on the client".

## Why the client

With the pool's floor fixed (round 225) the server runs every second at
10.78 to 11.02 us of CPU a READ, and the client sets the rate.  In
round 225's runs its 48 CPUs are 93.4 to 93.6% busy (sys 74, softirq
11), no CPU alone the limit (3 to 5 of them at 97% or more):

| run | IOPS | client us a READ | client busy, mean of 48 |
|---|---|---|---|
| `t2-r1973` (fix) | 4.63 M | 9.33 | 93.6% |
| `t2-r1977` (fix) | 4.53 M | 9.54 | 93.6% |
| `t2-r1975` (fix) | 4.48 M | 9.54 | 93.4% |
| `t2-r1972` (no fix) | 4.47 M | 9.45 | 92.8% |

At about 94% of 48 CPUs the client carries 4.7 to 4.8 M READs a second
at 9.33 to 9.54 us; 4.5 M every run needs its cost a few percent
lower, 0.3 to 0.4 us a READ.  Round 207 profiled it last (10.06 us a
READ then, on build 545's client).

## The run

[cli226.sh](cli226.sh): three settled-iops.sh runs of nfs4k.sh at
iodepth 96 (`RUNTIME=35`, the load 40 s), the server on sunrpc 7C99,
the client on build 554's own modules.  On the client, from the load's
eighth second: 12 s of `perf stat -I 1000 -a` (cycles, instructions,
`l2_rqsts.miss`, `longest_lat_cache.miss`) beside each second's READs,
joined by [csec.py](csec.py) into `csec.tsv`; then from second 21, 8 s
of round 161's profile (`perf record -a -g` at 999 Hz, its READs
counted, `cstages.awk`'s stages and leaves by command).  The cheapest
and the costliest run are then set side by side by stage and leaf.

## Results (30 November, from 04:18)

| run | IOPS | server us a READ | client us a READ (mpstat) | client us a READ (profile: fio, kworker) | perf's us a READ by second | client L2 misses a READ by second |
|---|---|---|---|---|---|---|
| `t2-r1980` | 4.54 M | 10.85 | 9.52 | 9.65 (2.28, 7.08) | 10.49 to 10.61 | 498 to 510 |
| `t2-r1981` | 4.52 M | 11.04 | 9.45 | 9.54 (2.29, 6.95) | 10.57 to 10.64 | 503 to 509 |
| `t2-r1982` | 4.55 M | 10.97 | 9.49 | 9.68 (2.34, 7.04) | 10.48 to 10.54 | 500 to 508 |

No new kernel warning; the audit clean after.

perf's figure by second counts every cycle of the 48 CPUs, the idle
ones' too, which spin in `cpu_idle_poll` (the client runs `idle=poll`):
it is higher than mpstat's and the profile's, which leave idle out,
and is read only for how it moves.  **It does not move**: no sawtooth
on the client, its cost flat through each 12 s.

## The cheapest and the costliest, by stage

[cmp226.py](cmp226.py) `1981 1982`, us of the client's CPU a READ by
the profile (fio / kworker / all):

| stage | `t2-r1981` | `t2-r1982` | difference |
|---|---|---|---|
| sunrpc client | 0.46 / 2.53 / 3.01 | 0.47 / 2.56 / 3.05 | +0.04 |
| NFS client | 0.60 / 0.57 / 1.17 | 0.60 / 0.56 / 1.16 | -0.01 |
| TCP/IP receive | 0.03 / 1.02 / 1.10 | 0.05 / 1.04 / 1.12 | +0.02 |
| TCP/IP send | 0.01 / 0.89 / 0.91 | 0.01 / 0.88 / 0.90 | -0.01 |
| scheduler, wakeups | 0.13 / 0.52 / 0.66 | 0.12 / 0.57 / 0.71 | +0.05 |
| workqueue | 0.04 / 0.55 / 0.59 | 0.04 / 0.52 / 0.57 | -0.02 |
| NIC driver (mlx5) | 0.07 / 0.44 / 0.56 | 0.08 / 0.46 / 0.60 | +0.04 |
| user space (fio, liburing) | 0.41 / 0.00 / 0.42 | 0.41 / 0.00 / 0.41 | -0.01 |
| io_uring | 0.29 / 0.04 / 0.33 | 0.30 / 0.04 / 0.34 | +0.01 |
| the rest | 0.98 | 0.97 | -0.01 |
| **all** | **9.54** | **9.67** | **+0.13** |

No leaf differs by more than 0.04 us a READ (`native_queued_spin_lock_slowpath`
0.27 against 0.23, `__list_add_valid_or_report` and `skb_clone` 0.035
each, one named where the other is inlined: sampling).

## So

**The client's cost does not swing**: flat by second in every run, and
9.45 to 9.52 us a READ (9.54 to 9.68 by the profile) across the three,
no stage apart by more than 0.05 us.  With round 225's fix the IOPS
runs read 4.48 to 4.63 M, five of six at 4.5 M or more (t2-r1973,
r1975, r1977, r1980 to r1982); the one below, t2-r1975, at 4.48.
There is no fast and slow state left to remove on either host.  To
read 4.5 M every run with room is to lower the client's steady cost,
about 9.5 us a READ on 48 CPUs about 94% busy: 0.3 us less a READ is
about 3% more IOPS.

Where it goes is as round 207 found: the sunrpc client 3.0 us (its
kworkers 2.5), TCP 2.0, the NFS client 1.2, the scheduler and
workqueue 1.25.  The largest leaf is the spin lock: `_raw_spin_lock`
0.95 us a READ, with `_bh` 0.25, `_irqsave` 0.15 and the slow path
0.23, 1.58 us in all (16%).  `cstages.awk` charges a lock to the stage
of its caller, so which locks those are is the next question: the
same profile's call graphs by the lock's caller (this round's
`perf.data` was removed from the client's `/dev/shm` after each run).
