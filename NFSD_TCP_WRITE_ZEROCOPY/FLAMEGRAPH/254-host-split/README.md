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
