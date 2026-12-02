# Round 253: does profiling lift a READ pass?

## Why

Mike, 1 December: "profiling seems to enable much higher results for
READ pass.. no profiling relegated to slower results of 80 or less".
Round 238 dismissed it: four plain passes against one profiled pass,
not interleaved, the profiled one reading lowest (79.70).  It then put
the earlier split down to the time of day.  That was too little to
dismiss it on.

2 December, the same split: every READ pass from 12:33 to 15:40 with
`perf` or bpftrace running on a host read 80 to 84, mostly 82 to 83.8
(t2-r2103 to r2124, profiled through `prof-read.sh`).  So did t2-r2104
(tracepoint counts and bpftrace on the server) and t2-r2110 (offcore
sampling on the client only, nothing on the server, 82.08).  The first
plain passes since the morning, t2-r2130 to r2133 (16:12 to 16:30),
read 78.30 to 80.25.  They also followed the IOPS runs and a WRITE pass
(t2-r2129, which trims and writes all eight drives).  Mike: "the runs
from the past 2 hours were very solid, 82-83+ so what has changed!?
was profiling used every READ pass?", "this is the same observation I
had yesterday and you dismissed it", "stop the trim A/B and run the
profiling A/B".

## What it runs

[`prof253.sh`](prof253.sh) `2135`: eight READ passes back to back,
N P N P P N P N (t2-r2135 to r2142).

- **P** is `prof-read.sh`, as every profiled pass that day:
  `perf record -a -g -e cycles` at a fixed period on both hosts, and
  `perf stat` on each CPU group, from the load's 25th second for 8 s.
- **N** is a plain `read-check.sh`.

Both run at `RUNTIME=55` and with `twoport.sh`'s trim (the pass's
default), so only the sampling differs.

What would decide it: P against N over the four of each, the pairs
agreeing.  If P reads higher, the next step is which host's sampling
does it (server only, client only), then why: sampling interrupts
every millisecond on every busy CPU change wake-up and softirq timing,
and round 246 found waking idle CPUs a large cost on the server.  If
they read alike, the WRITE pass before the low passes is next.

## Results
