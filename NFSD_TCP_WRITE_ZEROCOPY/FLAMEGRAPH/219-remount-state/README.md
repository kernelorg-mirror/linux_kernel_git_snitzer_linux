# FLAMEGRAPH round 219: does a remount alone flip the state?

Mike, 30 November: "yes, test whether remounting alone flips the
fast/slow state".  Round 215: an IOPS run is fast (nfsd 237 to 258 L2
refills a READ, 11.0 to 11.2 us of server CPU) or slow (302 to 312,
11.4 to 11.8).  Every settled-iops.sh run restarts nfs-server and
mounts afresh, so either could decide it.

[remount219.sh](remount219.sh): two sessions, S1 and S2, each one
nfs-server start carrying five nfs4k.sh runs at iodepth 96 (a new mount
each run, the same nfsd threads: the first thread's PID checked), with
8 s of perf stat on nfsd's CPUs (8-55) from the load's eighth second.
Server build 553 (sunrpc 4DC9, nfsd 547A, xeu 4FE2), client build 554.

## Results (30 November, 00:29 to 01:02)

| session | run | IOPS | server us a READ | client us a READ | nfsd L2 refills a READ | IPC | state |
|---|---|---|---|---|---|---|---|
| S1 | `t2-r1952` | 4.60 M | 10.99 | 9.50 | 236.9 | 1.290 | fast |
| S1 | `t2-r1953` | 4.54 M | 11.00 | 9.41 | 246.4 | 1.274 | fast |
| S1 | `t2-r1954` | 4.47 M | 11.60 | 9.56 | 305.9 | 1.193 | slow |
| S1 | `t2-r1955` | 4.50 M | 11.09 | 9.60 | 246.6 | 1.268 | fast |
| S1 | `t2-r1956` | 4.41 M | 11.76 | 9.69 | 304.6 | 1.188 | slow |
| S2 | `t2-r1957` | 4.41 M | 11.03 | 9.69 | 242.3 | 1.278 | fast |
| S2 | `t2-r1958` | 4.43 M | 11.56 | 9.64 | 302.7 | 1.194 | slow |
| S2 | `t2-r1959` | 4.50 M | 11.52 | 9.49 | 303.5 | 1.189 | slow |
| S2 | `t2-r1960` | 4.34 M | 11.65 | 9.73 | 302.8 | 1.195 | slow |
| S2 | `t2-r1961` | 4.42 M | 11.44 | 9.56 | 306.4 | 1.193 | slow |

The same nfsd PID through each session; the audit clean after each.

**The nfsd start does not decide the state**: it changes from run to
run inside one session (S1: fast, fast, slow, fast, slow).  Read then
as "a remount flips it"; rounds 221 and 222 found that the state
changes inside one run too, with nothing remounted, and round 223 what
drives it: the rtc's rqst pool (round 224, 225).
