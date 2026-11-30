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

perf's figure by second counts every cycle of the 48 CPUs, the idle
ones' too, which spin in `cpu_idle_poll` (the client runs `idle=poll`):
it is higher than mpstat's and the profile's, which leave idle out,
and is read only for how it moves.  **It does not move**: no sawtooth
on the client, its cost flat through each 12 s.
