#!/bin/bash
# remount219.sh: FLAMEGRAPH round 219 (Mike, 30 November: "yes, test
# whether remounting alone flips the fast/slow state").  Round 215: a run
# is fast (nfsd 237 to 258 L2 refills a READ, 11.0 to 11.2 us of server
# CPU) or slow (302 to 312, 11.4 to 11.8) from its start.  Every
# settled-iops.sh run restarts nfs-server on the way in (pool_mode
# percpu, 768 threads) and the client mounts afresh, so a run has both a
# new nfsd and a new mount.  Here one settled-iops.sh run carries five
# nfs4k.sh runs: one nfsd start, five mounts (twoport.sh mounts and
# unmounts each run; settled.sh restarts nfs-server only when a value
# changes, and none does between them).  Two such sessions, S1 and S2.
# If the state changes between runs inside a session, a remount alone
# flips it; if it holds inside each session and differs between them,
# the nfsd start decides it.  Each run: from the load's eighth second,
# 8 s of perf stat on nfsd's CPUs (8-55) of cycles, instructions and
# l2d_cache_refill, the READs counted over 7 s and scaled to 8, and the
# first nfsd thread's PID (the same PID: the same nfsd start).
cd /home/serviceadmin/snitm/kernel/linux/NFSD_TCP_WRITE_ZEROCOPY/xeu-rig || exit 1
. ./common.sh > /dev/null 2>&1
G=$L/remount-219; mkdir -p $G
say() { echo "$(date +%T) $*"; }
n=$(ls -d $L/t2-r[0-9]* 2>/dev/null | sed 's/.*t2-r//' | grep -E '^[0-9]+$' | sort -n | tail -1); N0=$((n + 1))
for i in $(seq $N0 $((N0 + 9))); do [ -e $L/t2-r$i ] && { say "t2-r$i exists"; exit 1; }; done
reads() { awk '/^proc3 /{print $9}' /proc/net/rpc/nfsd; }
watch() {	# watch <session> <log> <runs...>
	local s=$1 log=$2 n O W i r0 r1 t0 t1 p
	shift 2
	for n in "$@"; do
		O=$L/t2-r$n; W=$O/run/wire-sec.tsv
		for i in $(seq 6000); do [ -f $W ] && [ $(wc -l < $W) -ge 8 ] && break; sleep 0.2; done
		p=$(ps -C nfsd -o pid= --sort=start_time | head -1 | tr -d ' ')
		perf stat -C 8-55 -x, -e cycles,instructions,l2d_cache_refill -o $O/l2-stat.txt -- sleep 8 > /dev/null 2>&1 & pp=$!
		sleep 0.5; r0=$(reads); t0=$(date +%s.%N); sleep 7; r1=$(reads); t1=$(date +%s.%N)
		wait $pp
		for i in $(seq 600); do grep -q "t2-r$n 4k" $log && break; sleep 1; done
		line=$(grep "t2-r$n 4k" $log | tail -1)
		echo "$line" | awk -v n=$n -v s=$s -v p=$p -v R=$((r1 - r0)) -v S=$(echo "$t1 - $t0" | bc) -v F=$O/l2-stat.txt '
			BEGIN { while ((getline l < F) > 0) { split(l, a, ","); v[a[3]] = a[1] } }
			{ for (i = 1; i <= NF; i++) { if ($i == "IOPS") m = $(i - 2); if ($i == "busy") { k++; if (k == 1) b = $(i + 1); if (k == 2) c = $(i + 1) } } sub("%", "", b); sub("%", "", c)
			  r = R / S * 8
			  printf "%s t2-r%s: %.2f M IOPS, server %.2f us, client %.2f us of CPU a READ | nfsd a READ: L2 refills %.1f, IPC %.3f | nfsd PID %s\n", s, n, m, b / 100 * 64 / m, c / 100 * 48 / m, v["l2d_cache_refill"] / r, v["instructions"] / v["cycles"], p }'
	done
}
for s in S1 S2; do
	if [ $s = S1 ]; then a=$N0; else a=$((N0 + 5)); fi
	runs=$(seq $a $((a + 4)))
	say "session $s: one nfsd start, runs $(echo $runs | tr ' ' ' ')"
	watch $s $G/$s.log $runs & wp=$!
	./step.sh $G $s ./settled-iops.sh run ../FLAMEGRAPH/108-4k-randread/nfs4k.sh $(for r in $runs; do echo -n "$r:96 "; done) > $G/$s.log 2>&1
	wait $wp
	say "$s: $(grep 'settled again' $G/$s.log | tail -1)"
done
./settled.sh audit rest 2>&1 | tail -1
say "remount219 all done"
