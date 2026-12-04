# Round 238: a READ pass's length against its rate

## Why

Mike, 1 December: "profiling seems to enable much higher results for
READ pass.. no profiling relegated to slower results of 80 or less",
then "yes, run the RUNTIME=55 vs 40 A/B".  The eight profiled passes
since 1 December (t2-r2030, r2031, r2049 to r2053, r2057) read 78.81 to
82.24 GB/s, mean 80.93, five at 81.0 or more; the sixteen plain passes,
`read-check.sh` at its `RUNTIME=40`, a mean of about 79.9, one at 81.0.
Every profiled pass also ran at `RUNTIME=55`, and its profile covers
only 8 s of the 55: to lift a pass by 0.9 GB/s it would have to add
about 6 GB/s in its window.  Neither host idles deeply (the server has
no cpuidle driver, the client `idle=poll`).  So the length is the
likelier cause (round 237's README).

Looked up first: no round has set passes of different lengths against
each other.  Rounds 181, 186, 198 and 205 ran `RUNTIME=55` for their
profiles, none against 40.  Round 181's sampler of each drive's reads
by second is reused here.

## What it runs

[rt238.sh](rt238.sh), the server on sunrpc A70F (round 237), client
559: plain `read-check.sh` passes at `RUNTIME=55`, 40, 55, 40, then one
profiled at 55 (round 236's `prof236.sh`), each after an audit at rest
and beside a sampler of each drive's sectors read every second
(`/var/tmp/zc-run-logs/rt-238/samples-<n>.tsv`).

What decides it: the plain 55 s passes reading as the profiled ones
(about 81) and the 40 s ones about 80 says the length; both lengths
alike, with the profiled one higher, says the profile.  The rate by
second shows where in a run the difference sits.

## Results

The drives' read rate by second from [persec.awk](persec.awk) (all
eight summed, whole loaded seconds; seconds 1 to 10 are the warm-up).

| run | RUNTIME | READ GB/s | drives a / b, GB/s each | drives by second: s11-40 / s41-50 / s51+ |
|---|---|---|---|---|
| `t2-r2058` | 55 | 81.72, PASS | 9.9 to 10.0 / 10.4 to 10.5 | 81.71 / 81.66 / 81.76 |
| `t2-r2059` | 40 | 82.68, PASS | 10.4 to 10.5 / 10.2 to 10.3 | 82.64 / 82.81 / - |
| `t2-r2060` | 55 | 81.29, PASS | 10.1 to 10.2 / 10.1 to 10.2 | 81.10 / 81.50 / 81.56 |
| `t2-r2061` | 40 | 80.12, RERUN | 9.8 to 9.9 / 10.2 to 10.3 | 80.10 / 80.20 / - |
| `t2-r2062`, profiled | 55 | 79.70, FAIL | 10.1 to 10.2 / 9.9 | 79.43 / 79.92 / 79.81 |

t2-r2062's profile: server 113.58 us a READ (nfsd's CPUs 74.16, the
rings 39.42); in perf's 8 s (about seconds 26 to 34) the drives read
77.1 to 80.2 GB/s, no higher than the seconds around them.  The audit
clean after; sunrpc A70F throughout.

**Neither the profile nor the length lifts a pass.**  Plain passes at
55 s read 81.72 and 81.29, at 40 s 82.68 and 80.12; the profiled one,
79.70, the lowest of the five.  Every pass is flat by second, each
within about 1 GB/s of its own mean from its first measured second to
its last: a pass is fast or slow from its start, and its length only
averages the same rate over more seconds.

**What the earlier split was: the time of day.**  The plain passes on
558 that read 78.76 to 80.94 (t2-r2042, r2044 to r2048) ran from 20:03
to 20:44; every profiled pass on 558 ran after 20:47, when the drives
were in their fast state more often, and from 20:47 to 22:21 seven of
ten passes, profiled or not, 40 s or 55 s, read 81.0 or more.  Mike:
"call out shitty runs and the hardware will elevate and make you a
liar".  The drives' state drifts over tens of minutes, so a
comparison holds only with its arms interleaved in time, as rounds 237
and 238 were; a set of passes run at one time against a set run at
another measures the drift.
