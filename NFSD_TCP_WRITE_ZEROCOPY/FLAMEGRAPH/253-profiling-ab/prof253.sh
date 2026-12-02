#!/bin/bash
# prof253.sh <first run>: FLAMEGRAPH round 253, does profiling lift a
# READ pass (Mike, 1 December: "profiling seems to enable much higher
# results for READ pass.. no profiling relegated to slower results of 80
# or less"; 2 December: "run the profiling A/B")?  N P N P P N P N,
# back to back: P is prof-read.sh, as every profiled pass of 2 December
# (perf record -a -g -e cycles at a fixed period on both hosts, perf
# stat on each CPU group, from the load's 25th second for 8 s), N a
# plain read-check.sh.  Both at RUNTIME=55 and twoport.sh's trim (the
# pass's default), so only the sampling differs.
set -u
X=/home/serviceadmin/snitm/kernel/linux/NFSD_TCP_WRITE_ZEROCOPY/xeu-rig; cd "$X" || exit 1
. ./common.sh > /dev/null 2>&1
G=$L/prof-253; mkdir -p $G
say() { echo "$(date +%T) $*"; }
n=${1:?prof253.sh <first run number>}
for i in $(seq $n $((n + 7))); do [ -e $L/t2-r$i ] && { say "t2-r$i exists"; exit 1; }; done
for a in N P N P P N P N; do
	if [ $a = P ]; then
		RUNTIME=55 ./prof-read.sh $n "round 253 P" > $G/t2-r$n.out 2>&1
		v=$(grep -E '^[0-9:]+ t2-r' $G/t2-r$n.out | sed 's/^[0-9:]* t2-r[0-9]*: //')
	else
		RUNTIME=55 ./read-check.sh $n > $G/t2-r$n.out 2>&1
		v=$(grep -h 'read check' $G/t2-r$n.out | tail -1 | sed 's/.*read check: //')
	fi
	dr=$(grep -h 'drives of' $L/t2-r$n/run/drives.txt 2>/dev/null | sed 's/drives of \(.\) .*reading \([0-9.]* to [0-9.]*\).*/\1 \2/' | paste -sd',')
	say "$a t2-r$n: $v | drives $dr"
	n=$((n + 1))
done
./settled.sh audit rest 2>&1 | tail -1
say "prof253 all done"
