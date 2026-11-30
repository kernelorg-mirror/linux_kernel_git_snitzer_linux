# FLAMEGRAPH round 223: what the sawtooth follows

Mike, 30 November: "yes, run the per-second sampling".  Round 222:
nfsd's L2 refills a READ rise over about 37 s from about 230 to about
300 and drop at once.

[saw223.sh](saw223.sh): one settled-iops.sh run of nfs4k.sh at iodepth
96 for 130 s (`t2-r1968`), and from the load's eighth second 110 s of
`perf stat -I 1000` on nfsd's CPUs beside, every second, the NFSv3
counts, the rtc's pool (`pool_rqsts`, `pool_peak`, `pool_grown`,
`pool_shrunk`), its fallbacks and moves, the slabs' active objects and
`/proc/vmstat`'s allocation, reclaim and compaction counts
(`t2-r1968/saw.txt`).

## Results (30 November, 02:50 to 02:53)

4.29 M IOPS (a port's drop near the end), no new kernel warning.  Every
slab count, free pages, reclaim (none) and compaction (none) flat.  One
series follows the refills, the rtc's pool:

| seconds | rtc pool rqsts | nfsd L2 refills a READ |
|---|---|---|
| 1 to 75 | 768 (the thread count) | 294 to 310 |
| 76 to 84 | 1129 (grown) | 235 to 250 |
| 85 to 90 | 953 (decaying) | 238 to 247 |
| 91 to 92 | 783 | 244 to 249 |
| 93 to 99 | 1156 (grown) | 234 to 250 |
| 100 to 104 | 960 | 242 to 244 |
| 105 to 110 | 902 | 249 to 254 |

**The refills are high while the pool holds its floor, one rqst an
nfsd thread (768), and drop the second it grows**; they rise again as
it decays back, after a lag (the rqsts left are still the warm ones,
until the decay frees down to where the CPUs' own lists run empty).
Round 222's drops were growths.

Why: `svc_rtc_pool_put()` returns a rqst to the list of the CPU that
released it, and `svc_rtc_pool_get()` takes from this CPU's list, then
the shared one, then another CPU's.  At the floor nearly the whole pool
is in flight under 96 connections' load, so the CPUs' own lists run
empty and a call takes a rqst another CPU last wrote, its svc_rqst
(buffers, page arrays, reply state) cold in this CPU's L2: the extra
refills spread over every function of the call, as round 220 found.
Round 224 tests it by raising the floor.
