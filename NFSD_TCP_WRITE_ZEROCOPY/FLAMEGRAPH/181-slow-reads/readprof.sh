#!/bin/bash
# readprof.sh: FLAMEGRAPH round 181, the slow READ passes profiled
# (Mike, 23 November: "yes, write the profiled READ pass and run it").
# Some READ passes run 1 to 3 GB/s slow on any sunrpc (t2-r1508,
# r1526, r1529): all eight drives slowed by the same share, the rings
# 3 to 8 points busier.  Each pass here is read-check.sh with twoport's
# PROFILE=1 (perf stat of the rings' CPUs and nfsd's, then a cycles and
# an LLC-miss profile by symbol for each, from the window's second
# second; RUNTIME=55 for it), beside a sampler that writes every second
# each drive's reads completed, sectors read and reads in flight, and
# each ring CPU's softirq ticks (samples.tsv).  t2-r1531 on, at most five
# passes, until one reads under 81.8 GB/s and one 82.2 or more.  Not
# passes of record: the profile costs the run some of its rate, and they
# are only set against each other.  sunrpc 5C3E, nfsd 3B32.
set -u
X=/home/serviceadmin/snitm/kernel/linux/NFSD_TCP_WRITE_ZEROCOPY/xeu-rig; cd "$X" || exit 1
. ./common.sh > /dev/null 2>&1
say() { echo "$(date +%T) $*"; }
sampler() {	# sampler <file>: every second until killed
	local f=$1 t d cpu
	printf 't\tdev\treads\tsectors\tinflight\n' > $f
	while :; do
		t=$(date +%s.%N)
		for d in 0 1 2 3 4 5 6 7; do
			read -r r _ s _ _ _ _ _ _ _ _ < /sys/block/nvme${d}n1/stat
			read -r i _ < /sys/block/nvme${d}n1/inflight
			printf '%s\tnvme%s\t%s\t%s\t%s\n' $t $d $r $s $i
		done >> $f
		awk -v t=$t '$1 ~ /^cpu([0-7]|5[6-9]|6[0-3])$/ {printf "%s\t%s\t%s\t-\t-\n", t, $1, $8}' /proc/stat >> $f
		sleep 1
	done
}
slow=0 full=0
for n in 1531 1532 1533 1534 1535; do
	[ -e $L/t2-r$n ] && { say "t2-r$n exists"; exit 1; }
	mkdir -p $L/t2-r$n
	sampler $L/t2-r$n/samples.tsv & sp=$!
	PROFILE=1 RUNTIME=55 ./read-check.sh $n
	kill $sp; wait $sp 2> /dev/null
	g=$(grep '^total' $L/t2-r$n/run/summary.txt | grep -oE '[0-9]+\.[0-9]+' | head -1)
	say "t2-r$n $(grep -E '^drives of|^server CPUs busy|retransmits' $L/t2-r$n/run/summary.txt | tr '\n' ' ')"
	[ -n "$g" ] || { say "t2-r$n: no total"; exit 1; }
	awk -v g=$g 'BEGIN {exit !(g < 81.8)}' && slow=$((slow + 1))
	awk -v g=$g 'BEGIN {exit !(g >= 82.2)}' && full=$((full + 1))
	say "t2-r$n: $g GB/s; slow $slow, full $full"
	[ $slow -ge 1 ] && [ $full -ge 1 ] && break
done
say "readprof all done"
