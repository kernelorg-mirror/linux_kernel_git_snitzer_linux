# FLAMEGRAPH round 222: the state by second

Mike, 30 November: "yes, count in 1 s steps".  Round 221: the state
changes inside one run with nothing changed.

[sec222.sh](sec222.sh): one settled-iops.sh run of nfs4k.sh at iodepth
96 for 130 s (`t2-r1967`), and from the load's eighth second 110 s of
`perf stat -I 1000` on nfsd's CPUs (cycles, instructions,
l2d_cache_refill) beside each second's READs and the rtc's rebalancer
moves (`rebalanced`; every 250 ms at the settled setting).  The script's
own analysis failed (a division by zero on a second with no READs
counted, and its join of the two series misaligned, perf's intervals
running about 1.07 s on 48 CPUs); the series was joined again by perf's
own timestamps into `t2-r1967/sec2.tsv`.

## Results (30 November, 01:47 to 01:52)

4.51 M IOPS over the run, no new kernel warning.  nfsd's L2 refills a
READ by second (`sec2.tsv`), in short:

| seconds | refills a READ | IPC |
|---|---|---|
| 1 to 6 | 295 to 328 | 1.19 |
| 7.4 | 235, at once | 1.29 |
| 7 to 17 | 231 to 238 | 1.29 |
| 17 to 44 | rising, 242 to 297 | 1.28 to 1.21 |
| 44.4 | down at once to about 235 | |
| 81.3 | down at once again | |

**A sawtooth, not two states**: about 230, rising steadily over about
37 s to about 300, then down at once; a run's "state" is where in the
cycle its 8 s fell.  The rebalancer moved nothing (0 moves in the run),
so connection placement is not it.  The slow plateau is where the
rising edge stops: something builds up over tens of seconds and is
cleared at once.  Round 223 samples what could.
