# Round 252: the READ pass with and without twoport.sh's trim

## Why

Round 250 found that `twoport.sh` trims each data drive as it exports
it, right before the load, on every READ pass since 12 October, so
round 229's `TRIM=0` had removed only the pass's first trim (and its
120 s rest after).  Mike, 2 December: "make twoport.sh skip the trim
for READ passes".  Three passes back to back without any trim read
80.25, 78.55 and 78.30 GB/s (t2-r2130 to r2132; port a's drives 9.4 to
9.8 GB/s each), against 80.27 to 83.63 for that day's passes with it.
Mike: "put twoport.sh's trim back as the default for READ passes, and
run the trim A/B first".

## What was tried before

Round 229: back-to-back passes with both trims fell from 83.38 to 79.67
(t2-r2000 to r2005); four with only `twoport.sh`'s read 81.51 to 82.89
(t2-r2006 to r2009), not known then to have any.  Round 238: the rate
drifts by as much over tens of minutes, so only arms interleaved in
time compare.

## What it runs

[`trim252.sh`](trim252.sh) `2133`: eight READ passes back to back,
T N N T T N N T (t2-r2133 to r2140).  T is `TWO_TRIM=1`, the default
again (`twoport.sh` trims each drive before the load); N is
`TWO_TRIM=0`.  `read-check.sh`'s own trim stays off in both.  Each
pass's rate and each port's drives.

What would decide it: T against N over the four of each, the pairs
agreeing.  If T reads higher, the trim right before the load stays,
and round 229's account changes: what slowed back-to-back passes was
the second trim and its rest, not trimming as such.  If they read the
same, the trim is not what moves the pass.  Then it can go, as Mike
first asked.

## Results

Stopped after one pass (2 December, 16:25 to 16:36):

| run | arm | READ pass | drives each, GB/s |
|---|---|---|---|
| t2-r2133 | T | FAIL, 79.80 | a 9.8 to 10.0, b 10.1 to 10.2 |
| t2-r2134 | N | stopped in its load, kept as `t2-r2134.aborted` | |

With the trim back, the first pass read as low as the three without
it.  Mike then pointed to what had changed: "the runs from the past 2
hours were very solid, 82-83+ so what has changed!?  was profiling
used every READ pass?", the observation he made on 1 December, which
round 238 dismissed on one profiled pass.  Every pass at 82 to 83 that
day had `perf` or bpftrace running on a host; t2-r2130 to r2133, the
first with nothing running, read 78.30 to 80.25.  Mike: "stop the trim
A/B and run the profiling A/B": round 253.  The trim question waits on
it, since every pass of this A/B was plain.  The interrupted pass was
torn down by hand: the client's mounts, scope and irqbalance, the
server's exports, `settled.sh place` and `apply`, the audit clean.
