#!/bin/bash
# rt238.sh: FLAMEGRAPH round 238, a READ pass's length against its rate
# (Mike, 1 December: "yes, run the RUNTIME=55 vs 40 A/B").  The eight
# profiled passes since 1 December (RUNTIME=55) read a mean 80.93 GB/s,
# the sixteen plain ones (read-check.sh's RUNTIME=40) about 79.9.  Plain
# read-check.sh passes at RUNTIME=55, 40, 55, 40, then one profiled at
# 55 (round 236's prof236.sh), each after an audit at rest, each beside
# round 181's sampler of each drive's sectors read every second, so the
# rate by second shows where in the run a longer pass gains.
X=/home/serviceadmin/snitm/kernel/linux/NFSD_TCP_WRITE_ZEROCOPY/xeu-rig; cd "$X" || exit 1
. ./common.sh > /dev/null 2>&1
G=$L/rt-238; mkdir -p $G
say() { echo "$(date +%T) $*"; }
sampler() {	# sampler <file>: each drive's reads and sectors, every second
	local f=$1 t d r s
	printf 't\tdev\treads\tsectors\n' > $f
	while :; do
		t=$(date +%s.%N)
		for d in 0 1 2 3 4 5 6 7; do
			read -r r _ s _ < /sys/block/nvme${d}n1/stat
			printf '%s\tnvme%s\t%s\t%s\n' $t $d $r $s
		done >> $f
		sleep 1
	done
}
next() { n=$(ls -d $L/t2-r[0-9]* 2>/dev/null | sed 's/.*t2-r//' | grep -E '^[0-9]+$' | sort -n | tail -1); n=$((n + 1)); }
for rt in 55 40 55 40; do
	next; [ -e $L/t2-r$n ] && { say "t2-r$n exists"; exit 1; }
	./settled.sh audit rest > $G/audit-$n.txt 2>&1
	tail -1 $G/audit-$n.txt | grep -q 'the settled setting' || { say "t2-r$n: $(tail -1 $G/audit-$n.txt); stop"; exit 1; }
	sampler $G/samples-$n.tsv & sp=$!
	RUNTIME=$rt ./read-check.sh $n > $G/t2-r$n.log 2>&1
	kill $sp; wait $sp 2> /dev/null
	dr=$(grep -h 'drives of' $L/t2-r$n/run/drives.txt 2>/dev/null | sed 's/drives of \(.\) .*reading \([0-9.]* to [0-9.]*\).*/\1 \2/' | paste -sd',')
	say "RUNTIME=$rt t2-r$n: $(grep 'read check' $G/t2-r$n.log | tail -1 | sed 's/.*read check: //') | drives $dr"
done
next; sampler $G/samples-$n.tsv & sp=$!
../FLAMEGRAPH/236-read-profile-558/prof236.sh > $G/prof-$n.log 2>&1
kill $sp; wait $sp 2> /dev/null
say "profiled RUNTIME=55 $(grep -E "t2-r$n:" $G/prof-$n.log | sed 's/^[0-9:]* //')"
./settled.sh audit rest 2>&1 | tail -1
say "rt238 all done"
