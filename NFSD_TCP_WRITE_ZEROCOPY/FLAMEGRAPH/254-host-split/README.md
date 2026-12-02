# Round 254: which host's sampling lifts the READ pass

## Why

Round 253: `prof-read.sh`'s sampling lifted every READ pass, 81.26 GB/s
on average against 79.79 plain (t2-r2135 to r2142).  It samples both
hosts in the same 8 s, so it cannot say which.  Mike: "how is it you
don't know if its client or server that is enabling this?  read-prof
is profiling both or?", then "yes, run the host split now".

Two passes of 2 December had one host only: t2-r2104 (tracepoint
counts and bpftrace on the server) read 82.25, and t2-r2110 (offcore
sampling at a short period on the client only) read 82.08.  The
sampling covers 8 s of a 55 s load.  Round 238 argued that 8 s could
not lift a whole pass this much unless it moved the window by about
9 GB/s.  But no per-second record of the drives' reads was kept in
round 253, so where the lift sits is not known.

## What it runs

[`host254.sh`](host254.sh) `2143`: nine READ passes back to back,
N S C N C S N S C (t2-r2143 to r2151), each `read-check.sh` at
`RUNTIME=55` with `twoport.sh`'s trim:

- **N**: nothing sampled.
- **S**: the server only, `prof-read.sh`'s `perf record -a -g -e
  cycles -c 2000000` and its `perf stat` on nfsd's CPUs and the rings'.
- **C**: the client only, its `perf record -a -g -e cycles -c 3600000`
  and `perf stat -a`.

Each runs from the load's 25th second for 8 s, as in `prof-read.sh`,
and the data is discarded.  Every pass also runs round 238's sampler of
each drive's sectors read every second.
[`persec254.awk`](persec254.awk) gives the drives' read rate before,
in and after the 8 s window.

What would decide it:

- **S, C and N** over three passes each.
- **Where the lift sits.** If it sits in the window, the interrupts
  themselves do it while they run.  If it spans the whole load, it is
  something sampling leaves behind, or that runs with it.

## Results

(2 December, 17:29 to 18:16; no new kernel warning in any pass, the
audit at the settled setting after.)

| run | arm | READ pass | drives each, GB/s | drives by second: before the window / in it / after |
|---|---|---|---|---|
| t2-r2143 | N | RERUN, 80.59 | a 9.8 to 9.9, b 10.4 to 10.6 | 80.62 / 79.08 / 80.96 |
| t2-r2144 | S | RERUN, 80.41 | a 9.6, b 10.5 to 10.6 | 80.24 / 79.22 / 80.64 |
| t2-r2145 | C | PASS, 82.00 | a 9.9 to 10.0, b 10.5 to 10.6 | 81.87 / 82.07 / 81.93 |
| t2-r2146 | N | RERUN, 80.33 | a 10.1 to 10.2, b 10.0 to 10.1 | 80.21 / 80.20 / 80.29 |
| t2-r2147 | C | FAIL, 78.28 | a 9.5, b 10.0 to 10.1 | 77.66 / 78.66 / 78.42 |
| t2-r2148 | S | PASS, 81.59 | 10.2 to 10.3 | 81.45 / 82.13 / 81.39 |
| t2-r2149 | N | PASS, 82.46 | a 10.6 to 10.7, b 10.1 to 10.2 | 82.61 / 82.28 / 82.41 |
| t2-r2150 | S | FAIL, 79.02 | a 9.1 to 9.2, b 10.4 to 10.5 | 78.19 / 79.26 / 78.77 |
| t2-r2151 | C | PASS, 83.05 | a 10.2, b 10.6 to 10.7 | 82.52 / 83.59 / 83.06 |

**No arm stands apart: N 81.13, S 80.34, C 81.11 on average, each
spread over 3 to 5 GB/s.  And no pass is lifted in its window:** each
reads the same before the 8 s of sampling, in it and after, within
about 1 GB/s, sampled or not.  t2-r2151 read 82.52 before the client's
`perf` began.

## Conclusion

**Sampling does not lift a READ pass; round 253's four pairs were
chance.**  Over rounds 253 and 254, passes with sampling on a host read
80.94 on average (ten) and plain ones 80.36 (seven), each spread over 3
to 5 GB/s.  Four of four pairs in one direction has a one in sixteen
chance alone, and this round does not repeat it.  What the per-second
record shows is that **a pass's rate is set by the state it starts
in**, flat from its first loaded second to its last, and that state
moves by about 1.5 GB/s either way from one pass to the next, back to
back, on one setting: port a's drives at 9.1 to 10.7 GB/s each.

So round 238's conclusion on profiling stands after all, and round
253's README is corrected.  What the pass's state is, and what sets it
at a pass's start, is the open question.  An A/B on the READ pass needs
enough interleaved passes to see past ±1.5 GB/s: four of each is not
enough for a difference under about 2 GB/s.
