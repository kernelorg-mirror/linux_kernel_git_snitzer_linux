#!/bin/bash
# reset221.sh: FLAMEGRAPH round 221 (Mike, 30 November: "yes, run the
# connection reset test").  Round 219: a remount alone flips an IOPS run
# between fast (nfsd 237 to 258 L2 refills a READ) and slow (302 to
# 312); round 220: the slow state's extra refills are spread over all of
# nfsd's code, not on one lock.  A remount gives the server new
# connections and the client a new mount.  Here the mounts stay: one
# settled-iops.sh run of nfs4k.sh at iodepth 96 for 170 s (WARM=5
# RUNTIME=170), and in it, from the load's eighth second, 8 s windows of
# perf stat on nfsd's CPUs (8-55: cycles, instructions,
# l2d_cache_refill) with the READs counted over each.  Windows 0 and 1
# with nothing changed (does one mount hold its state?); then eight
# times: every NFS connection reset by the server (ss -K, local port
# 2049; the client reconnects on the same mounts and resends what was in
# flight), 6 s for the reconnects, a window.  If the state changes on a
# reset, the server's per-connection objects decide it; if it never
# does, the client's mount does.
cd /home/serviceadmin/snitm/kernel/linux/NFSD_TCP_WRITE_ZEROCOPY/xeu-rig || exit 1
. ./common.sh > /dev/null 2>&1
G=$L/reset-221; mkdir -p $G
say() { echo "$(date +%T) $*"; }
n=$(ls -d $L/t2-r[0-9]* 2>/dev/null | sed 's/.*t2-r//' | grep -E '^[0-9]+$' | sort -n | tail -1); n=$((n + 1))
[ -e $L/t2-r$n ] && { say "t2-r$n exists"; exit 1; }
O=$L/t2-r$n; mkdir -p $O
reads() { awk '/^proc3 /{print $9}' /proc/net/rpc/nfsd; }
nconn() { ss -tnH state established '( sport = :2049 )' | wc -l; }
win() {	# win <label>
	local r0 r1 t0 t1 pp f=$O/win-$1.txt
	perf stat -C 8-55 -x, -e cycles,instructions,l2d_cache_refill -o $f -- sleep 8 > /dev/null 2>&1 & pp=$!
	sleep 0.5; r0=$(reads); t0=$(date +%s.%N); sleep 7; r1=$(reads); t1=$(date +%s.%N)
	wait $pp
	awk -v w=$1 -v R=$((r1 - r0)) -v S=$(echo "$t1 - $t0" | bc) -v c=$(nconn) -F, '
		NF > 3 { v[$3] = $1 }
		END { r = R / S * 8; printf "window %s: %.2f M READs/s, %d connections | nfsd a READ: L2 refills %.1f, cycles %.0f, IPC %.3f\n", w, R / S / 1e6, c, v["l2d_cache_refill"] / r, v["cycles"] / r, v["instructions"] / v["cycles"] }' $f
}
(
	W=$O/run/wire-sec.tsv
	for i in $(seq 3000); do [ -f $W ] && [ $(wc -l < $W) -ge 8 ] && break; sleep 0.2; done
	say "t2-r$n: load up, $(nconn) connections"
	win 0; sleep 2; win 1
	for k in 1 2 3 4 5 6 7 8; do
		sleep 1
		c=$(nconn); ss -K -tnH state established '( sport = :2049 )' > /dev/null 2>&1
		say "reset $k: $c connections reset, $(nconn) left"
		sleep 6; win r$k
	done
) & wp=$!
./step.sh $G reset-$n env WARM=5 RUNTIME=170 ./settled-iops.sh run ../FLAMEGRAPH/108-4k-randread/nfs4k.sh $n:96 > $G/t2-r$n.log 2>&1
wait $wp
say "$(grep -E "t2-r$n 4k" $G/t2-r$n.log | tail -1 | cut -d' ' -f2-)"
grep -iE 'error|err=' $O/run.log | head -3
./settled.sh audit rest 2>&1 | tail -1
say "reset221 all done"
