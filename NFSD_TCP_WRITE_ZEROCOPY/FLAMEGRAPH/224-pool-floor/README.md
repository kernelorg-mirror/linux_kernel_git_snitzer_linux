# FLAMEGRAPH round 224: the pool's floor at 1152

Mike, 30 November: "yes, run three IOPS runs at 1152 threads".  Round
223: nfsd's L2 refills a READ sit at about 300 while the rtc's pool
holds its floor of one rqst an nfsd thread and drop to about 235 when
it grows.  The floor is the thread count, so raising the threads raises
it.

[t1152-224.sh](t1152-224.sh): settled-iops.sh at 1152 nfsd threads
(`EXP_NFSD_THREADS=1152`, a test setting; settled-iops.sh unchanged),
three runs of nfs4k.sh at iodepth 96, each with 12 s of `perf stat -I
1000` on nfsd's CPUs beside each second's READs and the pool's size,
and free memory before and after.

## Results (30 November, 03:01 to 03:11)

| run | IOPS | server us a READ | client us a READ | nfsd L2 refills a READ by second | pool |
|---|---|---|---|---|---|
| `t2-r1969` | 4.56 M | 10.95 | 9.37 | 244 233 237 235 232 234 234 236 234 233 234 234 | 1152 |
| `t2-r1970` | 4.53 M | 10.88 | 9.54 | 241 237 228 239 234 233 236 231 235 235 234 234 | 1152 |
| `t2-r1971` | 4.63 M | 10.92 | 9.43 | 241 229 223 235 225 226 229 226 228 227 227 228 | 1152 |

Free memory 110.1 GB before, 109.5 after (the 384 more threads and
their pool rqsts).  The audit clean after.

**Every second of all three runs in the fast state**, every run above
4.5 M: the pool's floor is the cause.  Round 225 raises the floor in
the code instead of the thread count.
