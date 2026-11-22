# Round 176: where the server's LLC read misses come from

Mike, 22 November: "yes, run the LLC-miss profile first", chosen in
round 175 ("Choosing round 176").  Round 175's fast profiles counted
140 LLC read misses and 320 L2 refills a 4 KiB READ on nfsd's CPUs,
about 9 KB from memory for each READ, and 30% of nfsd's cycles stalled
on memory (`profile-place.sh`, `t2-r1376` to r1381).  This round finds
which code takes them, and from its loads which structures, before
any change.

## The run: `profile-llc.sh`

One `settled-iops.sh` run of `nfs4k.sh <n>:96`, as round 160's
`profile.sh`, on build 546 with sunrpc `AE79328B434B82A375A342A` and
nfsd `FDC929E3275B75DD934AAAC` in `updates/`.  From the load's eighth
second, 8 s of two `perf record -a -g`, one sampling every 20011th
`ll_cache_miss_rd` and one every 50021st `l2d_cache_refill`, with
`perf stat` counting both beside them.  A sample stands for its period
of events, so samples x period / READs is misses a READ, by round
160's stages, by leaf function and by caller, for nfsd's CPUs and the
rings' apart, and `perf annotate` of the five leaves that miss most.

tardis2 has no SPE (only `armv8_pmuv3_0` and `arm_cmn_0`), so a sample
names an instruction a few after the load that missed, not the data
address.  The structure is read from the annotated loads.
