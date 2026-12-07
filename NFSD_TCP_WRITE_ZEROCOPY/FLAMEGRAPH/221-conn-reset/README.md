# FLAMEGRAPH round 221: resetting the connections inside one run

Mike, 30 November: "yes, run the connection reset test".  Round 219:
the state changes between runs of one nfsd start; round 220: the slow
state's refills are spread over all of nfsd's code.

[reset221.sh](reset221.sh): one settled-iops.sh run of nfs4k.sh at
iodepth 96 for 170 s (`t2-r1966`), and from the load's eighth second 8
s windows of perf stat on nfsd's CPUs (cycles, instructions,
l2d_cache_refill) with the READs counted over each: two windows with
nothing changed, then eight times every NFS connection reset by the
server (`ss -K`, local port 2049), 6 s for the reconnects, a window.

## Results (30 November, 01:41 to 01:45)

| window | READs/s | nfsd L2 refills a READ | cycles a READ | IPC | state |
|---|---|---|---|---|---|
| 0 | 4.39 M | 311.7 | 20756 | 1.186 | slow |
| 1 | 4.50 M | 240.4 | 19309 | 1.286 | fast |
| after reset 1 | 4.48 M | 266.6 | 19738 | 1.254 | between |
| after reset 2 | 4.42 M | 306.0 | 20549 | 1.199 | slow |
| after reset 3 | 4.41 M | 305.9 | 20595 | 1.200 | slow |
| after reset 4 | 4.40 M | 309.4 | 20654 | 1.195 | slow |
| after reset 5 | 4.28 M | 296.5 | 21378 | 1.157 | slow |
| after reset 6 | 4.40 M | 302.2 | 20515 | 1.200 | slow |
| after reset 7 | 4.50 M | 242.6 | 19280 | 1.291 | fast |
| after reset 8 | 4.46 M | 271.2 | 19845 | 1.247 | between |

Every reset reconnected all 96 connections.  The whole run: 4.43 M
IOPS, no new kernel warning, the audit clean after.

**The state changes inside one run with nothing changed** (windows 0
and 1: slow then fast on the same mounts and connections), and the
resets do not move it in step: neither the mount nor the server's
connections decide it.  It is a state in time; round 222 counts it by
second.
