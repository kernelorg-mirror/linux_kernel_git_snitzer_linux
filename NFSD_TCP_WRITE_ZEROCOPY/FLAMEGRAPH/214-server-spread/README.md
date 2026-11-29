# FLAMEGRAPH round 214: why the server's cost a READ differs between runs

Mike, 29 November: "yes, settle 554 and start round 214 with the server
comparison".  Round 213's five runs on the client's build 554 read
4.42 to 4.59 M IOPS, the client's CPU a READ 9.41 to 9.73 us in all of
them, the server's 10.88 and 11.02 in the two above 4.5 M and 11.68 to
11.73 in the other three.  The round finds what makes the difference.

`settled.sh` holds the client to build 554 since this round.
[spread214.sh](spread214.sh) runs the WRITE and READ passes on it
first (t2-r1909, r1910), then six runs profiled alike (t2-r1911 to
r1916): round 160's profile.sh on the server, and [conn.bt](conn.bt)
for 1 s later in the same load, each connection's receive and send
CPUs.  The guess to test, not yet shown: each mount places its 24
connections (12 a port) on the server's CPUs differently, and some
placements cost more.

## Results (29 November, 17:03 to 18:10)

**Passes on build 554**: WRITE t2-r1909 78.93 GB/s, no drive stepped
down; READ t2-r1910 78.83.  Mike: "the READ pass only being 78.83 is
concerning".  Not the connections: the ports read 39.15 and 39.68, the
rings 24 to 25% each, as in the 82 GB/s passes.  The drives set it, all
eight 99 to 100% busy, each reading 9.8 to 10.0 GB/s against 10.1 to
10.4 in rounds 179 to 182's passes (81.65 to 82.52, build 545 with its
`updates/` stack).  [readpass214.sh](readpass214.sh) ran two more:
t2-r1917 79.22 (each drive 9.9 to 10.0), t2-r1918 79.38 (9.7 to 10.1).
So build 554's READ pass is about 79, not a low run; the server is
unchanged since those passes, so the client's build 554 makes each
drive's reads slower, likely by more memory traffic a byte on the
server (the 26 November READ handoff: a drive's commands slow once
memory is busy).  Not yet measured.

**Six profiled IOPS runs** ([spread214.sh](spread214.sh); profile.sh's
perf record in each, so they compare with each other):

| run | IOPS | server us a READ | profile: nfsd / rings / all |
|---|---|---|---|
| t2-r1911 | 4.46 M | 11.62 | 10.55 / 2.77 / 13.32 |
| t2-r1912 | 4.45 M | 11.79 | 10.56 / 2.78 / 13.34 |
| t2-r1913 | 4.42 M | 11.73 | 10.60 / 2.80 / 13.39 |
| t2-r1914 | 4.42 M | 11.73 | 10.59 / 2.79 / 13.38 |
| t2-r1915 | 4.50 M | 11.09 | 10.13 / 2.77 / 12.90 |
| t2-r1916 | 4.47 M | 11.88 | 10.53 / 2.77 / 13.30 |

The fast run's 0.45 us less on nfsd's CPUs is spread over every stage,
about 5% each (TCP/IP send 1.54 against 1.64, RPC receive 1.46 against
1.54, nfsd READ and XDR 1.43 against 1.51, XFS 1.02 against 1.08, and so
on): the same code run slower, not more of it.  conn.bt's map: in every
run each connection receives on one ring CPU (80% of its segments) and
sends from one nfsd CPU, never the same; 48 send CPUs, two connections
each.  Nothing in that map tells the fast run from the others.

**Six counted IOPS runs** ([ipc214.sh](ipc214.sh): no perf record, 8 s
of per-CPU counters, rtc's placement), nfsd's CPUs:

| run | IOPS | server us | IPC | instr / cycles a READ | L2 refills | LLC reads | LLC misses | mem-stalled | CPUs mixing ports |
|---|---|---|---|---|---|---|---|---|---|
| t2-r1919 | 4.43 M | 11.70 | 1.195 | 24653 / 20622 | 306.5 | 576.8 | 112.2 | 30.6% | 22 of 48 |
| t2-r1920 | 4.44 M | 11.68 | 1.189 | 24654 / 20734 | 306.3 | 578.4 | 114.3 | 31.2% | 24 |
| t2-r1921 | 4.40 M | 11.78 | 1.191 | 24694 / 20737 | 308.0 | 577.7 | 113.1 | 30.8% | 18 |
| t2-r1922 | 4.55 M | 11.25 | 1.219 | 24655 / 20228 | 287.3 | 560.1 | 119.9 | 31.1% | 34 |
| t2-r1923 | 4.44 M | 11.68 | 1.189 | 24671 / 20751 | 305.9 | 576.0 | 113.8 | 31.3% | 28 |
| t2-r1924 | 4.47 M | 11.60 | 1.195 | 24668 / 20640 | 307.4 | 581.0 | 113.3 | 30.6% | 26 |

The rings are the same in all six (IPC 1.32 to 1.33, 40.6 L2 refills
and 29 LLC misses a READ, 32.4 to 33.1% memory-stalled).  The fast run
(t2-r1922) runs the same instructions a READ in about 500 fewer cycles,
with about 20 fewer L2 refills a READ (287 against 306 to 308) and 17
fewer LLC reads; its misses to memory are not fewer (120 against 112 to
114) and its memory-stalled share is the same.  So the slow runs do not
wait on memory more: they miss in their L2 more, lines served by the LLC
or another core.  The cycles explain about 2.3% of the 4% between the
server's CPU a READ in fast and slow runs.

Every run places two connections on each of nfsd's 48 CPUs.  The fast
run had the most CPUs whose two connections come from different ports
(34 of 48, against 18 to 28 in the slow runs), but t2-r1923, with 28,
was as slow as t2-r1921 with 18: one fast run in six does not say
whether the mix is the cause.
