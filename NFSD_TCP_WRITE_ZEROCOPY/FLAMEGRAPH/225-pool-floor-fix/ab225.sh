#!/bin/bash
# ab225.sh: FLAMEGRAPH round 225 (Mike, 30 November: "do the code fix,
# start round 225 for the code fix").  Round 224: at 1152 nfsd threads
# the rtc's rqst pool held 1152 and nfsd's L2 refills a READ stayed at
# 223 to 244 in every second, 4.53 to 4.63 M IOPS.  c36fb6f294654
# ("SUNRPC: Keep spare run-to-completion rqsts above the thread count")
# makes the pool's floor half again the thread count, so 768 threads
# hold 1152 rqsts.  A/B at settled-iops.sh's own 768 threads: A, build
# 553's sunrpc source built as an external module (sunrpc 9812); B, the
# same with c36fb6f294654 (7C99), each put in updates/ with
# swap-sunrpc.sh (no client connected between runs).  A B A B A B, one
# nfs4k.sh run at iodepth 96 each, with 12 s of nfsd's L2 refills a READ
# by second and the pool's size.  Then on B the WRITE and READ passes
# (AGENTS.md: a sunrpc change), and the server put back on its kernel's
# own sunrpc (updates/sunrpc.ko removed).
cd /home/serviceadmin/snitm/kernel/linux/NFSD_TCP_WRITE_ZEROCOPY/xeu-rig || exit 1
. ./common.sh > /dev/null 2>&1
G=$L/ab-225; mkdir -p $G
say() { echo "$(date +%T) $*"; }
RS=/sys/kernel/debug/nfsd/rtc_stats
A=/var/tmp/zc-run-logs/sunrpc-225-a/sunrpc/sunrpc.ko; B=/var/tmp/zc-run-logs/sunrpc-225-b/sunrpc/sunrpc.ko
declare -A SV=([A]=$(modinfo -F srcversion $A) [B]=$(modinfo -F srcversion $B))
n=$(ls -d $L/t2-r[0-9]* 2>/dev/null | sed 's/.*t2-r//' | grep -E '^[0-9]+$' | sort -n | tail -1); N0=$((n + 1))
for i in $(seq $N0 $((N0 + 8))); do [ -e $L/t2-r$i ] && { say "t2-r$i exists"; exit 1; }; done
arm() {
	local ko=$A; [ $1 = B ] && ko=$B
	SUNRPC_KO=$ko ./swap-sunrpc.sh > $G/swap-$2.log 2>&1
	./settled.sh apply > $G/apply-$2.txt 2>&1
	say "arm $1: sunrpc $(cat /sys/module/sunrpc/srcversion) (want ${SV[$1]}), $(tail -1 $G/apply-$2.txt)"
	[ "$(cat /sys/module/sunrpc/srcversion)" = "${SV[$1]}" ] || { say "arm $1 did not load; stop"; restore; exit 1; }
}
restore() {
	rm -f /lib/modules/$(uname -r)/updates/sunrpc.ko; depmod -a
	SUNRPC_KO=none ./swap-sunrpc.sh > $G/swap-restore.log 2>&1
	./settled.sh apply > $G/apply-restore.txt 2>&1
	say "back on the kernel's own sunrpc: $(cat /sys/module/sunrpc/srcversion), $(tail -1 $G/apply-restore.txt)"
}
cpu() { echo "$1" | awk '{ for (i = 1; i <= NF; i++) { if ($i == "IOPS") m = $(i - 2); if ($i == "busy") { k++; if (k == 1) s = $(i + 1); if (k == 2) c = $(i + 1) } } sub("%", "", s); sub("%", "", c); printf "%.2f M IOPS, server %.2f us, client %.2f us of CPU a READ", m, s / 100 * 64 / m, c / 100 * 48 / m }'; }
iops() {	# iops <arm> <n>
	local n=$2 O=$L/t2-r$2 sp line l2
	mkdir -p $O
	(
		W=$O/run/wire-sec.tsv
		for i in $(seq 1500); do [ -f $W ] && [ $(wc -l < $W) -ge 8 ] && break; sleep 0.2; done
		date +%s.%N > $O/pool-t0.txt
		perf stat -I 1000 -C 8-55 -x, -e cycles,instructions,l2d_cache_refill -o $O/pool-perf.txt -- sleep 12 > /dev/null 2>&1 &
		for s in $(seq 14); do
			echo "$(date +%s.%N) $(awk '/^proc3 /{print $9}' /proc/net/rpc/nfsd) $(awk '$1 == "pool_rqsts" {print $2}' $RS) $(cat /proc/fs/nfsd/threads)"
			sleep 1
		done > $O/pool-sec.txt
		wait
	) & sp=$!
	./step.sh $G iops-$n ./settled-iops.sh run ../FLAMEGRAPH/108-4k-randread/nfs4k.sh $n:96 > $G/t2-r$n.log 2>&1
	wait $sp
	line=$(grep -E "t2-r$n 4k" $G/t2-r$n.log | tail -1)
	l2=$(python3 -I ../FLAMEGRAPH/225-pool-floor-fix/l2sec.py $O)
	say "$1 t2-r$n: $(cpu "$line") | nfsd L2 refills a READ by second: $l2 | pool $(awk '{print $3}' $O/pool-sec.txt | sort -n | uniq | paste -sd,) | threads $(awk '{print $4}' $O/pool-sec.txt | sort -u | paste -sd,)"
}
n=$N0
for a in A B A B A B; do arm $a $n; iops $a $n; n=$((n + 1)); done
arm B $n
./write-check.sh $n > $G/t2-r$n.log 2>&1; say "B: WRITE pass t2-r$n: $(grep 'write check' $G/t2-r$n.log | tail -1)"; n=$((n + 1))
./read-check.sh $n > $G/t2-r$n.log 2>&1; say "B: READ pass t2-r$n: $(grep 'read check' $G/t2-r$n.log | tail -1)"; n=$((n + 1))
restore
./settled.sh audit rest 2>&1 | tail -1
say "ab225 all done"
