#!/bin/bash
# sec222.sh: FLAMEGRAPH round 222 (Mike, 30 November: "yes, count in 1 s
# steps").  Round 221: inside one run, with the mounts and connections
# kept, nfsd's L2 refills a READ went 312, 240, 267, 306 ... in 8 s
# windows: the fast and slow states switch while the load runs.  Here, at
# 1 s: one settled-iops.sh run of nfs4k.sh at iodepth 96 for 130 s
# (WARM=5 RUNTIME=130) and, from the load's eighth second, 110 s of
# perf stat -I 1000 on nfsd's CPUs (8-55: cycles, instructions,
# l2d_cache_refill) beside each second's READs and the rtc's
# "rebalanced" count (connections moved between nfsd CPUs; the
# rebalancer runs every svc_rtc_rebalance_ms, 250 at the settled
# setting).  Into $L/t2-r<n>/sec.tsv: second, READs, moves, L2 refills a
# READ, cycles a READ, IPC.  Then the seconds in each state and how the
# moves fall on the flips.
cd /home/serviceadmin/snitm/kernel/linux/NFSD_TCP_WRITE_ZEROCOPY/xeu-rig || exit 1
. ./common.sh > /dev/null 2>&1
G=$L/sec-222; mkdir -p $G
say() { echo "$(date +%T) $*"; }
n=$(ls -d $L/t2-r[0-9]* 2>/dev/null | sed 's/.*t2-r//' | grep -E '^[0-9]+$' | sort -n | tail -1); n=$((n + 1))
[ -e $L/t2-r$n ] && { say "t2-r$n exists"; exit 1; }
O=$L/t2-r$n; mkdir -p $O
RS=/sys/kernel/debug/nfsd/rtc_stats
say "rebalance every $(cat /sys/module/sunrpc/parameters/svc_rtc_rebalance_ms) ms, count $(cat /sys/module/sunrpc/parameters/svc_rtc_rebalance_count)"
(
	W=$O/run/wire-sec.tsv
	for i in $(seq 3000); do [ -f $W ] && [ $(wc -l < $W) -ge 8 ] && break; sleep 0.2; done
	perf stat -I 1000 -C 8-55 -x, -e cycles,instructions,l2d_cache_refill -o $O/sec-perf.txt -- sleep 110 > /dev/null 2>&1 &
	for s in $(seq 110); do
		# sample s at about s - 1 s after perf's start: second s is s to s + 1
		echo "$s $(awk '/^proc3 /{print $9}' /proc/net/rpc/nfsd) $(awk '$1 == "rebalanced" {print $2}' $RS)"
		sleep 1
	done > $O/sec-cnt.txt
	wait
	awk -F, 'FNR == NR { if ($1 ~ /^ *[0-9.]+$/) { s = int($1 + 0.5); v[s, $4] = $2; if (s > m) m = s } next }
		{ c[$1] = $2; b[$1] = $3 }
		END { print "s\treads\tmoves\tl2_a_read\tcycles_a_read\tipc"
			for (s = 1; s < 110 && s <= m; s++) { r = c[s + 1] - c[s]; if (r <= 0) continue
				printf "%d\t%d\t%d\t%.1f\t%.0f\t%.3f\n", s, r, b[s + 1] - b[s], v[s, "l2d_cache_refill"] / r, v[s, "cycles"] / r, v[s, "instructions"] / v[s, "cycles"] } }' \
		$O/sec-perf.txt FS=' ' $O/sec-cnt.txt > $O/sec.tsv
) & wp=$!
./step.sh $G sec-$n env WARM=5 RUNTIME=130 ./settled-iops.sh run ../FLAMEGRAPH/108-4k-randread/nfs4k.sh $n:96 > $G/t2-r$n.log 2>&1
wait $wp
say "$(grep -E "t2-r$n 4k" $G/t2-r$n.log | tail -1 | cut -d' ' -f2-)"
awk -F'\t' 'NR > 1 { st = $4 < 270 ? "F" : ($4 > 290 ? "S" : "m"); line = line st; n[st]++; mv[st] += $3; if (p != "" && st != p) { fl++; fm += $3 } else nf += $3; if (p != "") pairs++; p = st; tm += $3 }
	END { printf "states by second: %s\n", line; printf "seconds fast %d, slow %d, between %d; changes %d; moves %d in all, %.2f a second (%.2f in the seconds of a change, %.2f in the others)\n", n["F"], n["S"], n["m"], fl, tm, tm / (NR - 1), fl ? fm / fl : 0, (pairs - fl) ? nf / (pairs - fl) : 0 }' $O/sec.tsv
./settled.sh audit rest 2>&1 | tail -1
say "sec222 all done"
