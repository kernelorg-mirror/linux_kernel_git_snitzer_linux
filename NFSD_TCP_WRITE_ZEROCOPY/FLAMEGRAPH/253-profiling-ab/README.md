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

(2 December, 16:34 to 17:18; no new kernel warning in any pass, the
audit at the settled setting after.)

| run | arm | READ pass | drives each, GB/s |
|---|---|---|---|
| t2-r2135 | N | RERUN, 80.84 | a 10.3 to 10.5, b 9.9 to 10.0 |
| t2-r2136 | P | PASS, 82.84 | a 10.4 to 10.5, b 10.3 to 10.4 |
| t2-r2137 | N | FAIL, 77.54 | a 9.8 to 10.0, b 9.4 |
| t2-r2138 | P | FAIL, 79.68 | a 9.7, b 10.2 to 10.3 |
| t2-r2139 | P | RERUN, 80.73 | a 10.3 to 10.4, b 9.9 |
| t2-r2140 | N | FAIL, 79.80 | a 10.1 to 10.2, b 9.9 |
| t2-r2141 | P | PASS, 81.80 | a 10.3 to 10.4, b 10.2 to 10.3 |
| t2-r2142 | N | RERUN, 80.96 | a 10.0 to 10.1, b 10.3 to 10.4 |

**Profiling lifts the pass: P 81.26 GB/s on average against N 79.79,
+1.47, and every P above the N it is paired with** (+2.00, +2.14,
+0.93, +0.84, pairs in the order N P, N P, P N, P N).  The series also
drifts as a whole, which is why both arms sit below the 82 to 83 of
12:33 to 15:40.  Mike's observation of 1 December stands, and round
238's conclusion ("neither the profile nor the length lifts a pass")
does not.  Four pairs is modest; the direction is the same in each,
and as large as the drift that round 238 blamed instead.

What it means for every A/B since rounds 160 on: arms that were both
profiled, or both plain, compare.  A profiled arm against a plain one
does not.

Next, as planned: which host's sampling does it (server only, client
only), then why.

**Corrected by round 254:** sampling on either host alone did not lift
a pass (N 81.13, S 80.34, C 81.11 over three each), and no pass read
higher inside its 8 s of sampling than before it.  Over rounds 253 and
254 sampled passes read 80.94 and plain 80.36, each spread over 3 to 5
GB/s, so this round's four pairs in one direction were chance (one in
sixteen).  The comparisons rule above does not follow.
