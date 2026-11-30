#!/bin/bash
# callers220.sh: FLAMEGRAPH round 220 (Mike, 30 November: "yes, run fast
# and slow with call graphs").  Round 219: a remount alone flips a run
# between fast (nfsd 237 to 258 L2 refills a READ) and slow (302 to
# 312); round 215's samples put the extra refills on lock words
# (_raw_spin_lock, _raw_spin_unlock_irq and _irqrestore, down_read_trylock
# and __up_read, lock_sock_nested), on every nfsd CPU alike.  Here, the
# locks named: settled-iops.sh runs of nfs4k.sh at iodepth 96 until a
# fast and a slow run are both captured, at most six, each with 8 s from
# the load's eighth second of perf record -g of l2d_cache_refill on
# nfsd's CPUs (8-55), one sample every 50000 refills, the READs counted
# over the same window.  A run is fast at under 270 refills a READ and
# slow at over 290 (samples times 50000).  A run that is neither, or
# a second of a state already caught, has its l2.data removed (root's
# room).  Into $L/t2-r<n>/l2g.data and prof-window.txt.
cd /home/serviceadmin/snitm/kernel/linux/NFSD_TCP_WRITE_ZEROCOPY/xeu-rig || exit 1
. ./common.sh > /dev/null 2>&1
G=$L/callers-220; mkdir -p $G
say() { echo "$(date +%T) $*"; }
n=$(ls -d $L/t2-r[0-9]* 2>/dev/null | sed 's/.*t2-r//' | grep -E '^[0-9]+$' | sort -n | tail -1); N0=$((n + 1))
for i in $(seq $N0 $((N0 + 5))); do [ -e $L/t2-r$i ] && { say "t2-r$i exists"; exit 1; }; done
reads() { awk '/^proc3 /{print $9}' /proc/net/rpc/nfsd; }
us() { echo "$1" | awk '{ for (i = 1; i <= NF; i++) { if ($i == "IOPS") m = $(i - 2); if ($i == "busy") { k++; if (k == 1) s = $(i + 1); if (k == 2) c = $(i + 1) } } sub("%", "", s); sub("%", "", c); printf "%.2f M IOPS, server %.2f us, client %.2f us of CPU a READ", m, s / 100 * 64 / m, c / 100 * 48 / m }'; }
fast=; slow=
for n in $(seq $N0 $((N0 + 5))); do
	O=$L/t2-r$n; mkdir -p $O
	(
		W=$O/run/wire-sec.tsv
		for i in $(seq 1500); do [ -f $W ] && [ $(wc -l < $W) -ge 8 ] && break; sleep 0.2; done
		perf record -q -g -e l2d_cache_refill -c 50000 -C 8-55 -o $O/l2g.data -- sleep 8 > /dev/null 2>&1 & pp=$!
		sleep 0.5; r0=$(reads); t0=$(date +%s.%N); sleep 7; r1=$(reads); t1=$(date +%s.%N)
		wait $pp
		echo "reads $((r1 - r0)) seconds $(echo "$t1 - $t0" | bc)" > $O/prof-window.txt
	) & sp=$!
	./step.sh $G l2g-$n ./settled-iops.sh run ../FLAMEGRAPH/108-4k-randread/nfs4k.sh $n:96 > $G/t2-r$n.log 2>&1
	wait $sp
	line=$(grep -E "t2-r$n " $G/t2-r$n.log | tail -1)
	R=$(awk '{print $2}' $O/prof-window.txt); S=$(awk '{print $4}' $O/prof-window.txt)
	smp=$(perf report -q -i $O/l2g.data --no-children --sort sym -F sample -g none 2>/dev/null | awk '{s += $1} END {print s + 0}')
	l2=$(echo "$smp $R $S" | awk '{printf "%.1f", $1 * 50000 / ($2 / $3 * 8)}')
	st=mid; awk -v x=$l2 'BEGIN { exit !(x < 270) }' && st=fast; awk -v x=$l2 'BEGIN { exit !(x > 290) }' && st=slow
	keep=n
	[ $st = fast ] && [ -z "$fast" ] && { fast=$n; keep=y; }
	[ $st = slow ] && [ -z "$slow" ] && { slow=$n; keep=y; }
	[ $keep = n ] && rm -f $O/l2g.data
	say "t2-r$n: $(us "$line") | nfsd L2 refills a READ $l2 (sampled): $st$( [ $keep = y ] && echo ', kept' || echo ', samples removed')"
	[ -n "$fast" ] && [ -n "$slow" ] && break
done
say "fast ${fast:-none}, slow ${slow:-none}"
./settled.sh audit rest 2>&1 | tail -1
say "callers220 all done"
