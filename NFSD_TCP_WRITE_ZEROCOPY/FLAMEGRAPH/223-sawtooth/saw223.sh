#!/bin/bash
# saw223.sh: FLAMEGRAPH round 223 (Mike, 30 November: "yes, run the
# per-second sampling").  Round 222: nfsd's L2 refills a READ are a
# sawtooth, about 230 rising over about 37 s to about 300, then down at
# once (t2-r1967: drops at 7.4, 44.4 and 81.3 s); the rebalancer moved
# nothing.  Here, what builds up and clears on that cycle: one
# settled-iops.sh run of nfs4k.sh at iodepth 96 for 130 s, and from the
# load's eighth second 110 s of perf stat -I 1000 on nfsd's CPUs (8-55:
# cycles, instructions, l2d_cache_refill), its start's time taken
# beside it, and every second, with its time: the NFSv3 counts (null,
# getattr, lookup, access, read), the rtc's pool_rqsts, pool_peak,
# pool_grown, pool_shrunk, fallback_file_miss, fallback_partial and
# rebalanced, the slabs' active objects (nfsd_file, filp, dentry,
# xfs_inode, skbuff_head_cache, skbuff_fclone_cache, kmalloc-256, -1k,
# -4k, -8k, -16k), and /proc/vmstat's nr_free_pages, pgalloc_normal,
# pgfree, compact_stall, compact_migrate_scanned, pgscan_kswapd,
# pgsteal_kswapd, thp_fault_alloc, nr_slab_reclaimable and
# nr_slab_unreclaimable.  Into $L/t2-r<n>/: saw-perf.txt, saw-t0.txt,
# saw.txt (one line a second, key=value).
cd /home/serviceadmin/snitm/kernel/linux/NFSD_TCP_WRITE_ZEROCOPY/xeu-rig || exit 1
. ./common.sh > /dev/null 2>&1
G=$L/saw-223; mkdir -p $G
say() { echo "$(date +%T) $*"; }
n=$(ls -d $L/t2-r[0-9]* 2>/dev/null | sed 's/.*t2-r//' | grep -E '^[0-9]+$' | sort -n | tail -1); n=$((n + 1))
[ -e $L/t2-r$n ] && { say "t2-r$n exists"; exit 1; }
O=$L/t2-r$n; mkdir -p $O
RS=/sys/kernel/debug/nfsd/rtc_stats
sample() {
	echo -n "t=$(date +%s.%N)"
	awk '/^proc3 / { printf " null=%s getattr=%s lookup=%s access=%s read=%s", $3, $4, $6, $7, $9 }' /proc/net/rpc/nfsd
	awk '$1 ~ /^(pool_rqsts|pool_peak|pool_grown|pool_shrunk|fallback_file_miss|fallback_partial|rebalanced)$/ { printf " %s=%s", $1, $2 }' $RS
	awk '$1 ~ /^(nfsd_file|filp|dentry|xfs_inode|skbuff_head_cache|skbuff_fclone_cache|kmalloc-256|kmalloc-1k|kmalloc-4k|kmalloc-8k|kmalloc-16k)$/ { printf " slab_%s=%s", $1, $2 }' /proc/slabinfo
	awk '$1 ~ /^(nr_free_pages|pgalloc_normal|pgfree|compact_stall|compact_migrate_scanned|pgscan_kswapd|pgsteal_kswapd|thp_fault_alloc|nr_slab_reclaimable|nr_slab_unreclaimable)$/ { printf " %s=%s", $1, $2 }' /proc/vmstat
	echo
}
(
	W=$O/run/wire-sec.tsv
	for i in $(seq 3000); do [ -f $W ] && [ $(wc -l < $W) -ge 8 ] && break; sleep 0.2; done
	date +%s.%N > $O/saw-t0.txt
	perf stat -I 1000 -C 8-55 -x, -e cycles,instructions,l2d_cache_refill -o $O/saw-perf.txt -- sleep 110 > /dev/null 2>&1 &
	for s in $(seq 112); do sample; sleep 1; done > $O/saw.txt
	wait
) & wp=$!
./step.sh $G saw-$n env WARM=5 RUNTIME=130 ./settled-iops.sh run ../FLAMEGRAPH/108-4k-randread/nfs4k.sh $n:96 > $G/t2-r$n.log 2>&1
wait $wp
say "$(grep -E "t2-r$n 4k" $G/t2-r$n.log | tail -1 | cut -d' ' -f2-)"
say "samples: $(wc -l < $O/saw.txt), perf intervals: $(grep -c ',cycles,' $O/saw-perf.txt)"
./settled.sh audit rest 2>&1 | tail -1
say "saw223 all done"
