# Round 245: the profile in counted cycles

## Why

Mike, 2 December: "fix the profile method to use counted cycles".
Round 244 found that the stages profile (`perf record -e cycles -F
999`, rounds 160 on) weighs each sample by how busy its CPU is: at
GSO 256 KiB, which left nfsd's CPUs 14% less busy a READ by counted
cycles, the profile showed only 6% less and every other stage 8 to 12%
higher.  And its absolute "us a READ" were about 1.65 times the counted
cycles (70 us on nfsd's CPUs against 42).

## The change

- `160-read-cost/stages.awk` and `161-client-cost/cstages.awk` take
  `period=` (cycles a sample) and `ghz=` instead of `hz=`: a stage's
  "us a READ" is then its samples times the period at the clock, and
  the server's first lines give k cycles a READ beside them.  `hz=` is
  kept for reading old runs.
- [`xeu-rig/prof-read.sh`](../../xeu-rig/prof-read.sh) is the profiled
  READ pass from now on, round 236's `prof236.sh` with `perf record -e
  cycles -c` (2,000,000 on the server, 1 ms at the E1's fixed 2.0 GHz,
  round 231; 3,600,000 on the client, 1 ms at its 3.6 GHz all-core
  turbo), and `perf stat -e cycles` on nfsd's CPUs (8-55), the rings'
  (0-7, 56-63) and the client's in the same window, set beside the
  profile's in `cycles-check.txt`.  A round that profiles its own arms
  takes its `perf record` line and the awk call from it.

## What it runs

One pass, `prof-read.sh`, at the settled setting (sunrpc FEAD, xeu
472A at 256 KiB): it checks the method, not the rate.  What would
decide it: the profile's k cycles a READ within a few percent of perf
stat's on each CPU group, on both hosts.

## Results
