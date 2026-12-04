#!/bin/bash
# ab240.sh: FLAMEGRAPH round 240, net.core.skb_tx_defer_max 0 against
# 128 on sunrpc A70F (Mike, 1 December: "yes, start round 240 for
# skb_tx_defer_max").  At 0 an acknowledged reply skb is freed on the
# ring CPU that took the ACK (skb_release_data 3.92 us a READ there in
# t2-r2067) and nfsd's CPU takes its recycled page back
# (svc_reply_recycle_take 3.30).  At 128 the skb is freed on the CPU
# that built it.  Round 104 lost 3.4 GB/s of READs at 128 on build 534,
# before the reply recycle.  Interleaved (round 238: the drives' state
# drifts): READ passes at 0, 128, 0, 128, each with 8 s of the server's
# profile from the load's 25th second (round 236's step); IOPS runs at
# 0, 128, 0, 128 with CPU a READ; the WRITE pass at 128; then the host
# put back at the settled 0.
cd /home/serviceadmin/snitm/kernel/linux/NFSD_TCP_WRITE_ZEROCOPY/xeu-rig || exit 1
. ./common.sh > /dev/null 2>&1
FG=${FG:-/opt/FlameGraph}
G=$L/ab-240; mkdir -p $G
say() { echo "$(date +%T) $*"; }
[ "$(cat /sys/kernel/kexec_crash_loaded)" = 1 ] || { say "kdump not armed"; exit 1; }
[ -w /proc/sys/net/core/skb_tx_defer_max ] || { say "no skb_tx_defer_max"; exit 1; }
next() { n=$(ls -d $L/t2-r[0-9]* 2>/dev/null | sed 's/.*t2-r//' | grep -E '^[0-9]+$' | sort -n | tail -1); n=$((n + 1)); [ -e $L/t2-r$n ] && { say "t2-r$n exists"; exit 1; }; }
arm() {	# arm <defer max> <n>
	EXP_SKB_TX_DEFER_MAX=$1 ./settled.sh apply > $G/apply-$2.txt 2>&1
	[ "$(cat /proc/sys/net/core/skb_tx_defer_max)" = $1 ] || { say "skb_tx_defer_max not $1; stop"; finish; exit 1; }
}
finish() {
	./settled.sh apply > $G/apply-end.txt 2>&1
	say "back at the settled setting: skb_tx_defer_max $(cat /proc/sys/net/core/skb_tx_defer_max), $(tail -1 $G/apply-end.txt)"
}
reads() { awk '/^proc3 /{print $9}' /proc/net/rpc/nfsd; }
readprof() {	# readprof <defer max>
	local d=$1 O D sp R dr
	next; O=$L/t2-r$n D=/dev/shm/zc-s240-$n.data; arm $d $n; mkdir -p $O
	(
		W=$O/run/wire-sec.tsv
		for i in $(seq 3000); do [ -f $W ] && [ $(wc -l < $W) -ge 25 ] && break; sleep 0.2; done
		perf record -q -N -a -g -e cycles -F 999 -o $D -- sleep 8 > /dev/null 2>&1 & pp=$!
		sleep 0.5; r0=$(reads); t0=$(date +%s.%N); sleep 8; r1=$(reads); t1=$(date +%s.%N)
		wait $pp
		echo "reads $((r1 - r0)) seconds $(echo "$t1 - $t0" | bc)" > $O/prof-window.txt
	) & sp=$!
	EXP_SKB_TX_DEFER_MAX=$d ./read-check.sh $n > $G/t2-r$n.log 2>&1
	wait $sp
	R=$(awk '{print $2}' $O/prof-window.txt)
	perf script --kallsyms=/proc/kallsyms -i $D -F comm,cpu,ip,sym 2>/dev/null | awk -v reads=$R -v hz=999 -v out=$O -f ../FLAMEGRAPH/160-read-cost/stages.awk > $O/stages.txt
	rm -f $D
	for g in nfsd rings; do [ -s $O/$g.folded ] && $FG/flamegraph.pl --title "t2-r$n defer $d $g, READ pass" $O/$g.folded > $O/$g.svg 2>/dev/null; done
	dr=$(grep -h 'drives of' $O/run/drives.txt 2>/dev/null | sed 's/drives of \(.\) .*reading \([0-9.]* to [0-9.]*\).*/\1 \2/' | paste -sd',')
	say "defer $d READ t2-r$n: $(grep 'read check' $G/t2-r$n.log | tail -1 | sed 's/.*read check: //') | drives $dr | $(head -1 $O/stages.txt | sed 's/.*samples: //') | release_data rings $(awk '$NF == "skb_release_data" {print $1}' $O/leaf-rings.txt), recycle_take nfsd $(awk '$NF == "svc_reply_recycle_take" {print $1}' $O/leaf-nfsd.txt)"
}
cpu() { echo "$1" | awk '{ for (i = 1; i <= NF; i++) { if ($i == "IOPS") m = $(i - 2); if ($i == "busy") { k++; if (k == 1) s = $(i + 1); if (k == 2) c = $(i + 1) } } sub("%", "", s); sub("%", "", c); printf "%.2f M IOPS, server %.2f us, client %.2f us of CPU a READ", m, s / 100 * 64 / m, c / 100 * 48 / m }'; }
iops() {	# iops <defer max>
	local d=$1 line
	next; arm $d $n
	EXP_SKB_TX_DEFER_MAX=$d ./step.sh $G iops-$n ./settled-iops.sh run ../FLAMEGRAPH/108-4k-randread/nfs4k.sh $n:96 > $G/t2-r$n.log 2>&1
	line=$(grep -E "t2-r$n 4k" $G/t2-r$n.log | tail -1)
	say "defer $d IOPS t2-r$n: $(cpu "$line") | $(echo "$line" | grep -o 'p99[^|]*' | head -1) | $(echo "$line" | grep -o 'new kernel warnings [0-9]*')"
}
for d in 0 128 0 128; do readprof $d; done
for d in 0 128 0 128; do iops $d; done
next; arm 128 $n
EXP_SKB_TX_DEFER_MAX=128 ./write-check.sh $n > $G/t2-r$n.log 2>&1
say "defer 128 WRITE t2-r$n: $(grep 'write check' $G/t2-r$n.log | tail -1 | sed 's/.*write check: //')"
finish
./settled.sh audit rest 2>&1 | tail -1
say "ab240 all done"
