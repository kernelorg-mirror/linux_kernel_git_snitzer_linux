#!/bin/bash
# ab-wsize.sh: FLAMEGRAPH round 196, step 3 (Mike, 25 November: "yes,
# run the 256K wsize A/B").  Framed WRITE passes (round 195's wframe.sh,
# DEPTH=1 for the drives' depth and idle time) on EF5C in turns: A, the
# settled 512 KiB WRITEs at window 10 (t2-r1694, r1696), and B, 256 KiB
# WRITEs (the client's wsize, twoport.sh's WSIZE=) at window 20, the
# same bytes in flight a target (t2-r1695, r1697).  For each: the rate,
# memory a byte, the region in use, the drives' depth, the budget's
# admissions, pauses and copies, nfsd's and the rings' CPUs busy, and
# the rings' tail drops.  The budget stays 8198 pages (write-check.sh's).
set -u
X=/home/serviceadmin/snitm/kernel/linux/NFSD_TCP_WRITE_ZEROCOPY/xeu-rig; cd "$X" || exit 1
. ./common.sh > /dev/null 2>&1
LD=/var/tmp/zc-run-logs/ab-wsize-196; mkdir -p $LD
say() { echo "$(date +%T) $*"; }
for n in 1694 1695 1696 1697; do [ -e $L/t2-r$n ] && { say "t2-r$n exists"; exit 1; }; done
[ "$(cat /sys/kernel/kexec_crash_loaded)" = 1 ] || { say "kdump not armed"; exit 1; }
[ "$(ss -Htn state established '( sport = :2049 )' | wc -l)" = 0 ] || { say "a client is connected"; exit 1; }
[ "$(cat /sys/module/sunrpc/srcversion)" = EF5C4F276ACB7ADF5A4CCA3 ] || { say "sunrpc is not EF5C"; exit 1; }
./settled.sh audit rest 2>&1 | tail -1 | grep -q 'the settled setting' || { say "not settled"; exit 1; }
S=/sys/module/sunrpc/parameters/svc_tcp_rx_budget_stats
for r in 1694:A:524288:10 1695:B:262144:20 1696:A:524288:10 1697:B:262144:20; do
	IFS=: read -r n s ws win <<< "$r"
	say "t2-r$n $s: wsize $ws, window $win"
	a=$(cat $S)
	WSIZE=$ws TARGET_WINDOW=$win DEPTH=1 ../FLAMEGRAPH/195-write-depth/wframe.sh $n > $LD/wframe-$n.out 2>&1
	b=$(cat $S)
	d=$(printf '%s\n%s\n' "$a" "$b" | awk 'NR == 1 {for (i = 1; i < NF; i += 2) v[$i] = $(i + 1); next} {for (i = 1; i < NF; i += 2) if ($i == "admitted" || $i == "target_paused" || $i == "copies") printf "%s +%d ", $i, $(i + 1) - v[$i]}')
	O=$L/t2-r$n
	say "t2-r$n $s: $(grep -E 'write check' $LD/wframe-$n.out | sed 's/.*write check: //')"
	say "t2-r$n $s: $(cut -d'|' -f2- $O/frame.txt 2>/dev/null)"
	say "t2-r$n $s: $d| $(grep -m1 'region pages in use, sampled' $O/run/summary.txt | sed 's/.*lower bound of the peak): /region in use: /')"
	say "t2-r$n $s: drives $(sed -n 1p $O/depth.txt 2>/dev/null)"
	say "t2-r$n $s: $(awk '$1 == "Average:" && $2 ~ /^[0-9]+$/ {c = $2; b = 100 - $NF; if (c >= 8 && c <= 55) {nb += b; nn++} else {rb += b; rn++}} END {printf "nfsd CPUs %.1f%% busy, ring CPUs %.1f%%", nb / nn, rb / rn}' $O/run/srv-mpstat.txt 2>/dev/null)"
	say "t2-r$n $s: $(grep -h '^rings of' $O/run/summary.txt | grep -oE 'drops tail [0-9]+' | awk '{s += $3; if ($3 > m) m = $3} END {printf "tail drops %d, the most on a ring %d", s, m}')"
	say "t2-r$n $s: geometry: $(grep -oE 'wsize [0-9]+' $O/run/geometry.txt | head -1), $(grep -oE 'window [0-9]+' $O/run/geometry.txt | head -1)"
done
./settled.sh audit rest 2>&1 | tail -1 | sed "s/^/$(date +%T) after: /"
say "ab-wsize all done"
