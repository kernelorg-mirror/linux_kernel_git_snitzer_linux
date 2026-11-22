#!/bin/bash
# profile-place.sh [first] [count]: FLAMEGRAPH round 175, profile-y.sh's
# profile runs with each run's connection placement and cache counters
# beside them (Mike, 21 November: "yes, add placement and cache-miss
# counters to the profile runs"), to tell whether a slow run's low
# replies a pass and low IPC come from where its connections land.  Each
# run is profile-y.sh <n> 1 (one profile-net.sh run, its rtc counters,
# connections and cred costs); beside it, from the load's eighth second
# (when profile.sh's perf record starts), a sampler writes into
# $L/t2-r<n>/:
# - placed.txt: rtc_stats' "placed" line (CPU:connections) at the start
#   of the window and 4 s in, which the run's rtc_stats.delta loses;
# - cache-stat.txt: 8 s of perf stat -a -A on cycles, instructions,
#   l2d_cache_refill, ll_cache_rd, ll_cache_miss_rd and
#   stall_backend_mem (Neoverse-N2), counted per CPU.
# Then per run: the CPUs with connections and how many each, IPC, L2
# refills and LLC read misses a READ and the share of cycles stalled on
# memory, for nfsd's CPUs (8-55) and the rings' apart.  Runs t2-r<first>
# on, <count> of them: 1376 and 6 when not given.  NFSD_SV is passed to
# profile-y.sh (the fixed nfsd's FDC929E3275B75DD934AAAC when not given).
# RTC_SNAP=1 also copies the whole of rtc_stats into $L/t2-r<n>/conn/ at
# the load's fourth second (rtc-s4.txt, before perf), its eighth (s8),
# 4 s on (s12) and at the end of perf stat's 8 s (s16); SUNRPC_SV is
# passed to profile-y.sh.
cd /home/serviceadmin/snitm/kernel/linux/NFSD_TCP_WRITE_ZEROCOPY/xeu-rig || exit 1
. ./common.sh > /dev/null 2>&1
F=${1:-1376}; C=${2:-6}
export NFSD_SV=${NFSD_SV:-FDC929E3275B75DD934AAAC}
RS=/sys/kernel/debug/nfsd/rtc_stats
EV=cycles,instructions,l2d_cache_refill,ll_cache_rd,ll_cache_miss_rd,stall_backend_mem
say() { echo "$(date +%T) $*"; }
for n in $(seq $F $((F + C - 1))); do [ -e $L/t2-r$n ] && { say "t2-r$n exists"; exit 1; }; done
sampler() {	# sampler <n>: waits for the run's eighth second, as profile.sh
	local n=$1 O=$L/t2-r$1 W=$L/t2-r$1/run/wire-sec.tsv i
	if [ "${RTC_SNAP:-0}" = 1 ]; then
		for i in $(seq 3000); do [ -f $W ] && [ $(wc -l < $W) -ge 4 ] && break; sleep 0.2; done
		[ -f $W ] && { mkdir -p $O/conn; cat $RS > $O/conn/rtc-s4.txt; }
	fi
	for i in $(seq 3000); do [ -f $W ] && [ $(wc -l < $W) -ge 8 ] && break; sleep 0.2; done
	[ -f $W ] || return
	perf stat -a -A -x, -e $EV -o $O/cache-stat.txt -- sleep 8 > /dev/null 2>&1 &
	local p=$!
	snap() { [ "${RTC_SNAP:-0}" = 1 ] && { mkdir -p $O/conn; cat $RS > $O/conn/rtc-$1.txt; }; }
	{ snap s8; echo "t0 $(grep '^placed' $RS)"; sleep 4; snap s12; echo "t4 $(grep '^placed' $RS)"; } > $O/placed.txt
	wait $p
	snap s16
}
summary() {	# summary <n>
	local O=$L/t2-r$1 R
	R=$(awk '{print $2}' $O/prof-window.txt)
	awk '$1 == "t4" { for (i = 3; i <= NF; i++) { split($i, a, ":"); c++; t += a[2]; k[a[2]]++ } }
	END { printf "  placed (4 s in): %d conns on %d CPUs;", t, c; for (x in k) printf " %d CPUs with %s;", k[x], x; print "" }' $O/placed.txt
	awk -F, -v R=$R '$1 ~ /^CPU/ { c = substr($1, 4) + 0; g = (c >= 8 && c <= 55) ? "nfsd" : "rings"; v[g, $4] += $2 }
	END { for (g = 0; g < 2; g++) { n = g ? "rings" : "nfsd"; cy = v[n, "cycles"]; if (!cy) continue;
		printf "  %-5s IPC %.3f, L2 refills %.0f, LLC reads %.0f, LLC read misses %.0f a READ, LLC miss %.1f%%, memory-stalled %.1f%% of cycles\n",
		n, v[n, "instructions"] / cy, v[n, "l2d_cache_refill"] / R, v[n, "ll_cache_rd"] / R,
		v[n, "ll_cache_miss_rd"] / R, 100 * v[n, "ll_cache_miss_rd"] / v[n, "ll_cache_rd"], 100 * v[n, "stall_backend_mem"] / cy } }' $O/cache-stat.txt
	grep -c '<not counted>\|<not supported>' $O/cache-stat.txt | awk '$1 > 0 {print "  cache-stat: " $1 " counts missing"}'
}
for n in $(seq $F $((F + C - 1))); do
	sampler $n & sp=$!
	../FLAMEGRAPH/175-xfs-ilock/profile-y.sh $n 1
	wait $sp
	summary $n
done
say "profile-place all done"
