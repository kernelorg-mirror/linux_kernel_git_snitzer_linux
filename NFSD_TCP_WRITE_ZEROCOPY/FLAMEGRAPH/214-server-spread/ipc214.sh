#!/bin/bash
# ipc214.sh: FLAMEGRAPH round 214 (Mike, 29 November: "yes, measure IPC
# and memory stalls per run next").  t2-r1915 cost nfsd's CPUs 10.13 us a
# READ in the profile and the five other runs 10.53 to 10.60, the
# difference spread over every stage (about 5% each), the rings the
# same: the same code slower, not more of it.  Six settled-iops.sh runs
# of nfs4k.sh at iodepth 96 (t2-r1919 to r1924) with no perf record, so
# that their rate is round 213's, and in each, from the load's eighth
# second, 8 s of perf stat -a -A (counting, no sampling) of cycles,
# instructions, stall_backend_mem, stall_frontend, l2d_cache_refill,
# ll_cache_rd and ll_cache_miss_rd per CPU (cycles beside six counters,
# none multiplexed), the READs counted over the same 8 s, and the rtc's
# "placed" lines (CPU:connections) at its start: into $L/t2-r<n>/
# cache-stat.txt, prof-window.txt and placed.txt.  Then per run, for
# nfsd's CPUs (8-55) and the rings' apart: IPC, instructions and cycles
# a READ, memory-stalled and frontend-stalled shares of cycles, L2
# refills, LLC reads and LLC read misses a READ.
cd /home/serviceadmin/snitm/kernel/linux/NFSD_TCP_WRITE_ZEROCOPY/xeu-rig || exit 1
. ./common.sh > /dev/null 2>&1
G=/var/tmp/zc-run-logs/ipc-214; mkdir -p $G
EV=cycles,instructions,stall_backend_mem,stall_frontend,l2d_cache_refill,ll_cache_rd,ll_cache_miss_rd
RS=/sys/kernel/debug/nfsd/rtc_stats
say() { echo "$(date +%T) $*"; }
for n in $(seq 1919 1924); do [ -e $L/t2-r$n ] && { say "t2-r$n exists"; exit 1; }; done
reads() { awk '/^proc3 /{print $9}' /proc/net/rpc/nfsd; }
cpu() { echo "$1" | awk -v n=$2 '{ for (i = 1; i <= NF; i++) { if ($i == "IOPS") m = $(i - 2); if ($i == "busy") { k++; if (k == 1) s = $(i + 1); if (k == 2) c = $(i + 1) } } sub("%", "", s); sub("%", "", c); printf "t2-r%s: server %.2f us, client %.2f us of CPU a READ\n", n, s / 100 * 64 / m, c / 100 * 48 / m }'; }
for n in $(seq 1919 1924); do
	O=$L/t2-r$n; mkdir -p $O
	(
		W=$O/run/wire-sec.tsv
		for i in $(seq 1500); do [ -f $W ] && [ $(wc -l < $W) -ge 8 ] && break; sleep 0.2; done
		awk '/^placed/,0' $RS > $O/placed.txt 2>/dev/null
		perf stat -a -A -x, -e $EV -o $O/cache-stat.txt -- sleep 8 > /dev/null 2>&1 & pp=$!
		sleep 0.5; r0=$(reads); t0=$(date +%s.%N); sleep 7; r1=$(reads); t1=$(date +%s.%N)
		wait $pp
		echo "reads $((r1 - r0)) seconds $(echo "$t1 - $t0" | bc)" > $O/prof-window.txt
	) &
	sp=$!
	./step.sh $G ipc-$n ./settled-iops.sh run ../FLAMEGRAPH/108-4k-randread/nfs4k.sh $n:96 > $G/t2-r$n.log 2>&1
	wait $sp
	line=$(grep -E "t2-r$n " $G/t2-r$n.log | tail -1); say "$(echo "$line" | cut -d' ' -f2-)"; cpu "$line" $n
	R=$(awk '{print $2}' $O/prof-window.txt); S=$(awk '{print $4}' $O/prof-window.txt)
	awk -F, -v R=$R -v S=$S -v n=$n '$1 ~ /^CPU/ { c = substr($1, 4) + 0; g = (c >= 8 && c <= 55) ? "nfsd" : "rings"; v[g, $4] += $2 }
	END { r = R / S * 8; for (k = 0; k < 2; k++) { g = k ? "rings" : "nfsd"; cy = v[g, "cycles"]
		printf "t2-r%s %-5s IPC %.3f | a READ: %.0f instructions, %.0f cycles, L2 refills %.1f, LLC reads %.1f, LLC read misses %.1f | memory-stalled %.1f%%, frontend-stalled %.1f%% of cycles\n", n, g,
		v[g, "instructions"] / cy, v[g, "instructions"] / r, cy / r, v[g, "l2d_cache_refill"] / r, v[g, "ll_cache_rd"] / r, v[g, "ll_cache_miss_rd"] / r,
		100 * v[g, "stall_backend_mem"] / cy, 100 * v[g, "stall_frontend"] / cy } }' $O/cache-stat.txt | tee $O/ipc.txt
done
./settled.sh audit rest 2>&1 | tail -1
say "ipc214 all done"
