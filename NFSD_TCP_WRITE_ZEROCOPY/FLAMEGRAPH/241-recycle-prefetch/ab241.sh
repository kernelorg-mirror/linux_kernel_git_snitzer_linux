#!/bin/bash
# ab241.sh: FLAMEGRAPH round 241, the recycled reply pages prefetched
# before svc_reply_recycle_take() tests them (Mike, 2 December: "yes,
# start round 241 for the recycle fix").  Round 239: the take cost
# 3.30 us a READ of nfsd's CPU, one remote miss a page, one after
# another.  A: A70F, tardis2's sunrpc (updates/); B: A70F with
# eb86e77433932 (FEAD).  Each swapped in with swap-sunrpc.sh,
# interleaved (round 238: the drives' state drifts): READ passes A B A B
# with 8 s of the server's profile from the load's 25th second, IOPS
# A B A B with CPU a READ, the WRITE pass on B, then A70F put back.
cd /home/serviceadmin/snitm/kernel/linux/NFSD_TCP_WRITE_ZEROCOPY/xeu-rig || exit 1
. ./common.sh > /dev/null 2>&1
FG=${FG:-/opt/FlameGraph}
G=$L/ab-241; mkdir -p $G
say() { echo "$(date +%T) $*"; }
A=$L/sunrpc-237-mark/sunrpc/sunrpc.ko; B=$L/sunrpc-241-prefetch/sunrpc/sunrpc.ko
declare -A SV=([A]=$(modinfo -F srcversion $A) [B]=$(modinfo -F srcversion $B))
[ "$(cat /sys/kernel/kexec_crash_loaded)" = 1 ] || { say "kdump not armed"; exit 1; }
next() { n=$(ls -d $L/t2-r[0-9]* 2>/dev/null | sed 's/.*t2-r//' | grep -E '^[0-9]+$' | sort -n | tail -1); n=$((n + 1)); [ -e $L/t2-r$n ] && { say "t2-r$n exists"; exit 1; }; }
cur=
restore() {
	SUNRPC_KO=$A ./swap-sunrpc.sh > $G/swap-restore.log 2>&1
	./settled.sh apply > $G/apply-restore.txt 2>&1
	say "back on A70F: sunrpc $(cat /sys/module/sunrpc/srcversion), $(tail -1 $G/apply-restore.txt)"
}
arm() {	# arm <A|B> <n>
	local ko=$A; [ $1 = B ] && ko=$B
	if [ "$cur" != $1 ]; then
		SUNRPC_KO=$ko ./swap-sunrpc.sh > $G/swap-$2.log 2>&1; cur=$1
	fi
	./settled.sh apply > $G/apply-$2.txt 2>&1
	[ "$(cat /sys/module/sunrpc/srcversion)" = "${SV[$1]}" ] || { say "arm $1 did not load; stop"; restore; exit 1; }
	tail -1 $G/apply-$2.txt | grep -q 'the settled setting' || { say "arm $1 not settled; stop"; restore; exit 1; }
}
reads() { awk '/^proc3 /{print $9}' /proc/net/rpc/nfsd; }
readprof() {	# readprof <A|B>
	local a=$1 O D sp R dr
	next; O=$L/t2-r$n D=/dev/shm/zc-s241-$n.data; arm $a $n; mkdir -p $O
	(
		W=$O/run/wire-sec.tsv
		for i in $(seq 3000); do [ -f $W ] && [ $(wc -l < $W) -ge 25 ] && break; sleep 0.2; done
		perf record -q -N -a -g -e cycles -F 999 -o $D -- sleep 8 > /dev/null 2>&1 & pp=$!
		sleep 0.5; r0=$(reads); t0=$(date +%s.%N); sleep 8; r1=$(reads); t1=$(date +%s.%N)
		wait $pp
		echo "reads $((r1 - r0)) seconds $(echo "$t1 - $t0" | bc)" > $O/prof-window.txt
	) & sp=$!
	./read-check.sh $n > $G/t2-r$n.log 2>&1
	wait $sp
	R=$(awk '{print $2}' $O/prof-window.txt)
	perf script --kallsyms=/proc/kallsyms -i $D -F comm,cpu,ip,sym 2>/dev/null | awk -v reads=$R -v hz=999 -v out=$O -f ../FLAMEGRAPH/160-read-cost/stages.awk > $O/stages.txt
	rm -f $D
	for g in nfsd rings; do [ -s $O/$g.folded ] && $FG/flamegraph.pl --title "t2-r$n $a $g, READ pass" $O/$g.folded > $O/$g.svg 2>/dev/null; done
	dr=$(grep -h 'drives of' $O/run/drives.txt 2>/dev/null | sed 's/drives of \(.\) .*reading \([0-9.]* to [0-9.]*\).*/\1 \2/' | paste -sd',')
	say "$a READ t2-r$n: $(grep 'read check' $G/t2-r$n.log | tail -1 | sed 's/.*read check: //') | drives $dr | $(head -1 $O/stages.txt | sed 's/.*samples: //') | recycle_take nfsd $(awk '$NF == "svc_reply_recycle_take" {print $1}' $O/leaf-nfsd.txt), release_data rings $(awk '$NF == "skb_release_data" {print $1}' $O/leaf-rings.txt)"
}
cpu() { echo "$1" | awk '{ for (i = 1; i <= NF; i++) { if ($i == "IOPS") m = $(i - 2); if ($i == "busy") { k++; if (k == 1) s = $(i + 1); if (k == 2) c = $(i + 1) } } sub("%", "", s); sub("%", "", c); printf "%.2f M IOPS, server %.2f us, client %.2f us of CPU a READ", m, s / 100 * 64 / m, c / 100 * 48 / m }'; }
iops() {	# iops <A|B>
	local a=$1 line
	next; arm $a $n
	./step.sh $G iops-$n ./settled-iops.sh run ../FLAMEGRAPH/108-4k-randread/nfs4k.sh $n:96 > $G/t2-r$n.log 2>&1
	line=$(grep -E "t2-r$n 4k" $G/t2-r$n.log | tail -1)
	say "$a IOPS t2-r$n: $(cpu "$line") | $(echo "$line" | grep -o 'p99[^|]*' | head -1) | $(echo "$line" | grep -o 'new kernel warnings [0-9]*')"
}
for a in A B A B; do readprof $a; done
for a in A B A B; do iops $a; done
next; arm B $n
./write-check.sh $n > $G/t2-r$n.log 2>&1
say "B WRITE t2-r$n: $(grep 'write check' $G/t2-r$n.log | tail -1 | sed 's/.*write check: //')"
restore
./settled.sh audit rest 2>&1 | tail -1
say "ab241 all done"
