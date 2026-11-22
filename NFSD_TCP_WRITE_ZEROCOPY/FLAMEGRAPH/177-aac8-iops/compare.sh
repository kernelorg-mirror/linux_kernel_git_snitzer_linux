#!/bin/bash
# compare.sh [runs...]: FLAMEGRAPH round 177, profile-place.sh's runs set
# side by side (Mike, 22 November: "Can you get new profile runs on the
# 'slow boot' and compare?").  Runs t2-r1376 to r1381 (the boot before,
# all fast) and t2-r1400 to r1405 (this boot) when not given.  Each run
# goes to "fast" (3.65 M or more) or "slow" (below 3.65) by its IOPS.
# Prints a row a run (IOPS, server us from mpstat, replies a pass, budget
# exhausted, CPUs with 1/2/3 connections, IPC, L2 refills, LLC read
# misses, memory-stalled share on nfsd's CPUs), then for fast and slow
# the mean us a READ by stage, by network path and by leaf on nfsd's
# CPUs, the leaves by how much more a slow run spends.
L=/var/tmp/zc-run-logs
RUNS=${*:-"1376 1377 1378 1379 1380 1381 1400 1401 1402 1403 1404 1405"}
T=$(mktemp -d); trap 'rm -rf $T' EXIT
iops() { grep -h -o "exit 0, [0-9.]* M IOPS (ports [0-9.]* / [0-9.]*" $L/546/t2-r$1.prof.log 2>/dev/null | tail -1 | awk '{print $3, $7 "/" $9}'; }
printf "%-9s %-5s %5s %-11s %7s %6s %8s %-9s %6s %5s %5s %6s\n" run boot IOPS "a/b" "srv us" "r/pass" "bud exh" "1/2/3" IPC L2 LLC "stall"
for n in $RUNS; do
	O=$L/t2-r$n; [ -d $O ] || continue
	set -- $(iops $n); m=$1; ab=$2
	g=$(awk -v m=$m 'BEGIN { print (m >= 3.65) ? "fast" : "slow" }'); echo "$n $g" >> $T/groups
	boot=$([ $n -lt 1390 ] && echo before || echo this)
	R=$(awk '{print $2}' $O/prof-window.txt)
	srv=$(grep -h -o "server busy [0-9]*%" $L/546/t2-r$n.prof.log | tail -1 | awk -v m=$m '{sub("%", "", $3); printf "%.2f", $3 / 100 * 64 / m}')
	rp=$(awk '{v[$1]=$2} END {if (v["send_batches"]) printf "%.2f %d", v["sends"]/v["send_batches"], v["budget_exhausted"]}' $O/conn/rtc_stats.delta)
	pl=$(awk '$1 == "t4" { for (i = 3; i <= NF; i++) { split($i, a, ":"); k[a[2]]++ } } END { printf "%d/%d/%d", k[1], k[2], k[3] }' $O/placed.txt)
	cc=$(awk -F, -v R=$R '$1 ~ /^CPU/ { c = substr($1, 4) + 0; if (c >= 8 && c <= 55) v[$4] += $2 }
		END { printf "%.3f %.0f %.0f %.1f%%", v["instructions"] / v["cycles"], v["l2d_cache_refill"] / R, v["ll_cache_miss_rd"] / R, 100 * v["stall_backend_mem"] / v["cycles"] }' $O/cache-stat.txt)
	printf "t2-r%-5s %-6s %4s %-11s %7s %6s %8s %-9s %s\n" $n $boot $m $ab $srv $rp $pl "$cc"
done
echo
# mean of a two-column table ("<value> <name>") over each group
mean() {	# mean <file in each run dir> <awk to print "name value" lines>
	local f=$1 prog=$2
	while read n g; do awk -v g=$g "$prog" $L/t2-r$n/$f; done < $T/groups |
		awk '{ s[$1, $2] += $3; seen[$2] = 1 } END { for (k in seen) print k, s["fast", k], s["slow", k] }' |
		while read k f s; do echo "$k ${f:-0} ${s:-0}"; done > $T/sum
	nf=$(awk '$2 == "fast"' $T/groups | wc -l); ns=$(awk '$2 == "slow"' $T/groups | wc -l)
	awk -v nf=$nf -v ns=$ns '{ a = nf ? $2 / nf : 0; b = ns ? $3 / ns : 0; printf "%-44s %7.3f %7.3f %+7.3f\n", $1, a, b, b - a }' $T/sum
}
echo "groups: fast $(awk '$2 == "fast" {printf "%s ", $1}' $T/groups)| slow $(awk '$2 == "slow" {printf "%s ", $1}' $T/groups)"
printf "\n%-44s %7s %7s %7s\n" "stage (us a READ, all CPUs)" fast slow "slow-fast"
mean stages.txt 'NF >= 5 && $(NF) ~ /%$/ && $(NF-1) ~ /^[0-9.]+$/ { n = ""; for (i = 1; i <= NF - 4; i++) n = n (n ? "_" : "") $i; print g, n, $(NF-1) }' | sort -k4 -gr
printf "\n%-44s %7s %7s %7s\n" "network path (us a READ)" fast slow "slow-fast"
mean netstages.txt '/ all +[0-9.]+ us/ { for (i = 1; i <= NF; i++) if ($i == "all") v = $(i + 1); n = $0; sub(/ +nfsd .*/, "", n); gsub(/[ ,]+/, "_", n); print g, substr(n, 1, 44), v }' | sort -k4 -gr
printf "\n%-44s %7s %7s %7s\n" "leaf on nfsd's CPUs (us a READ), by slow-fast" fast slow "slow-fast"
mean leaf-nfsd.txt '{ print g, $4, $1 }' | sort -k4 -gr | head -25
