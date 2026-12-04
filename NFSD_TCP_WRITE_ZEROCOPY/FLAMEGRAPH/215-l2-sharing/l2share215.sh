#!/bin/bash
# l2share215.sh: FLAMEGRAPH round 215 (Mike, 29 November: "yes", start
# with the cache-line sharing profile, "run ten more placement-recording
# runs after these").  Round 214's fast run (t2-r1922) took about 20
# fewer L2 refills a READ than the slow ones at the same instructions.
# perf c2c needs Arm SPE, which tardis2 does not expose (no arm_spe PMU),
# so in its place:
#
# Part A, until a fast run (server CPU a READ at most 11.25 us) and a
# slow one (at least 11.5 us) are both captured, at most six runs:
# settled-iops.sh runs of nfs4k.sh at iodepth 96, and from the load's
# eighth second 8 s of perf record of l2d_cache_refill on nfsd's CPUs
# (8-55, one sample every 20000 refills, no call graph: which code
# takes the refills), beside the CMN's hnf_snp_sent and hnf_snp_fwded
# (snoops the home nodes sent, and those a core's cache answered with
# the line: lines moved between cores), the READs counted over the same
# window.  Into $L/t2-r<n>/l2.data, cmn.txt and prof-window.txt.
#
# Part B, ten runs: no sampling; ipc214.sh's per-CPU counters and the
# CMN's two, the rtc's "placed" lines at the window's start, and 1 s of
# conn.bt (each connection's receive and send CPUs) from the load's
# eighteenth second: into cache-stat.txt, cmn.txt, placed.txt, conn.txt.
cd /home/serviceadmin/snitm/kernel/linux/NFSD_TCP_WRITE_ZEROCOPY/xeu-rig || exit 1
. ./common.sh > /dev/null 2>&1
P=../FLAMEGRAPH/215-l2-sharing; G=/var/tmp/zc-run-logs/l2share-215; mkdir -p $G
EV=cycles,instructions,stall_backend_mem,stall_frontend,l2d_cache_refill,ll_cache_rd,ll_cache_miss_rd
CMN=arm_cmn_0/hnf_snp_sent/,arm_cmn_0/hnf_snp_fwded/
RS=/sys/kernel/debug/nfsd/rtc_stats
N0=${N0:-1925}
say() { echo "$(date +%T) $*"; }
for n in $(seq $N0 $((N0 + 15))); do [ -e $L/t2-r$n ] && { say "t2-r$n exists"; exit 1; }; done
reads() { awk '/^proc3 /{print $9}' /proc/net/rpc/nfsd; }
us() { echo "$1" | awk '{ for (i = 1; i <= NF; i++) { if ($i == "IOPS") m = $(i - 2); if ($i == "busy") { k++; if (k == 1) s = $(i + 1); if (k == 2) c = $(i + 1) } } sub("%", "", s); sub("%", "", c); printf "%.2f %.2f\n", s / 100 * 64 / m, c / 100 * 48 / m }'; }
waitsec() { local W=$1/run/wire-sec.tsv i; for i in $(seq 1500); do [ -f $W ] && [ $(wc -l < $W) -ge $2 ] && return; sleep 0.2; done; }
window() {	# $1 run dir, $2 extra perf command
	local O=$1 pp cp r0 r1 t0 t1
	waitsec $O 8
	awk '/^placed/,0' $RS > $O/placed.txt 2>/dev/null
	eval "$2" & pp=$!
	perf stat -a -x, -e $CMN -o $O/cmn.txt -- sleep 8 > /dev/null 2>&1 & cp=$!
	sleep 0.5; r0=$(reads); t0=$(date +%s.%N); sleep 7; r1=$(reads); t1=$(date +%s.%N)
	wait $pp $cp
	echo "reads $((r1 - r0)) seconds $(echo "$t1 - $t0" | bc)" > $O/prof-window.txt
}
cmnline() {
	local R=$(awk '{print $2}' $1/prof-window.txt) S=$(awk '{print $4}' $1/prof-window.txt)
	awk -F, -v R=$R -v S=$S '/hnf_snp_sent/ { s = $1 } /hnf_snp_fwded/ { f = $1 } END { r = R / S * 8; printf "a READ: snoops sent %.1f, lines forwarded from another core %.1f", s / r, f / r }' $1/cmn.txt
}
run() {	# $1 n, $2 tag, $3 extra perf command
	local n=$1 O=$L/t2-r$1 sp line
	mkdir -p $O
	window $O "$3" & sp=$!
	./step.sh $G $2-$n ./settled-iops.sh run ../FLAMEGRAPH/108-4k-randread/nfs4k.sh $n:96 > $G/t2-r$n.log 2>&1
	wait $sp
	line=$(grep -E "t2-r$n " $G/t2-r$n.log | tail -1); say "$(echo "$line" | cut -d' ' -f2-)"
	set -- $(us "$line"); SU=$1
	say "t2-r$n: server $1 us, client $2 us of CPU a READ | $(cmnline $O)"
}
n=$N0; fast=; slow=
while [ $n -lt $((N0 + 6)) ]; do
	O=$L/t2-r$n
	run $n l2 "perf record -q -e l2d_cache_refill -c 20000 -C 8-55 -o $O/l2.data -- sleep 8 > /dev/null 2>&1"
	R=$(awk '{print $2}' $O/prof-window.txt); S=$(awk '{print $4}' $O/prof-window.txt)
	perf report -q -i $O/l2.data --no-children --sort sym -F overhead,sample,sym 2>/dev/null | sort -k2,2nr | head -40 |
		awk -v R=$R -v S=$S '{ r = R / S * 8; printf "  %6.1f refills a READ  %s\n", $2 * 20000 / r, $NF }' > $O/l2-top.txt
	say "t2-r$n top L2 refills by code:"; head -12 $O/l2-top.txt
	awk -v u=$SU 'BEGIN { exit !(u <= 11.25) }' && fast=$n
	awk -v u=$SU 'BEGIN { exit !(u >= 11.5) }' && slow=$n
	n=$((n + 1))
	[ -n "$fast" ] && [ -n "$slow" ] && break
done
say "part A: fast ${fast:-none}, slow ${slow:-none}"
for i in $(seq 10); do
	O=$L/t2-r$n
	(
		waitsec $O 18
		bpftrace -q $P/conn.bt > $G/conn-$n.txt 2>&1
	) &
	bp=$!
	run $n place "perf stat -a -A -x, -e $EV -o $O/cache-stat.txt -- sleep 8 > /dev/null 2>&1"
	wait $bp; cp $G/conn-$n.txt $O/conn.txt
	R=$(awk '{print $2}' $O/prof-window.txt); S=$(awk '{print $4}' $O/prof-window.txt)
	awk -F, -v R=$R -v S=$S -v n=$n '$1 ~ /^CPU/ { c = substr($1, 4) + 0; g = (c >= 8 && c <= 55) ? "nfsd" : "rings"; v[g, $4] += $2 }
	END { r = R / S * 8; for (k = 0; k < 2; k++) { g = k ? "rings" : "nfsd"; cy = v[g, "cycles"]
		printf "t2-r%s %-5s IPC %.3f | a READ: %.0f instructions, %.0f cycles, L2 refills %.1f, LLC reads %.1f, LLC read misses %.1f | memory-stalled %.1f%%\n", n, g,
		v[g, "instructions"] / cy, v[g, "instructions"] / r, cy / r, v[g, "l2d_cache_refill"] / r, v[g, "ll_cache_rd"] / r, v[g, "ll_cache_miss_rd"] / r,
		100 * v[g, "stall_backend_mem"] / cy } }' $O/cache-stat.txt | tee $O/ipc.txt
	n=$((n + 1))
done
./settled.sh audit rest 2>&1 | tail -1
say "l2share215 all done"
