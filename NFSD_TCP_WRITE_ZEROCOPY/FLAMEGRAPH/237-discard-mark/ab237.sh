#!/bin/bash
# ab237.sh: FLAMEGRAPH round 237, the discard mark's walk skipped until
# svc_reply_tx_discard is set (Mike, 1 December: "yes, start round 237
# for the discard mark fix").  Round 236: svc_reply_tx_discard_mark()
# took 1.05 us a READ of nfsd's CPU with the switch off.  A: build 558's
# sunrpc source rebuilt as an external module (4CA9); B: the same with
# fbd95263895f8 (A70F), the static key.  Each put in updates/ with
# swap-sunrpc.sh, A B A B, a READ pass at RUNTIME=55 each with 8 s of
# the server's profile from the load's 25th second (round 236's step):
# us a READ by stage and the mark's leaf.  Then on B the WRITE pass, the
# READ pass and one IOPS run (AGENTS.md: a sunrpc change), and the
# server put back on its kernel's own sunrpc until Mike decides.
cd /home/serviceadmin/snitm/kernel/linux/NFSD_TCP_WRITE_ZEROCOPY/xeu-rig || exit 1
. ./common.sh > /dev/null 2>&1
FG=${FG:-/opt/FlameGraph}
G=$L/ab-237; mkdir -p $G
say() { echo "$(date +%T) $*"; }
A=$L/sunrpc-237-base/sunrpc/sunrpc.ko; B=$L/sunrpc-237-mark/sunrpc/sunrpc.ko
declare -A SV=([A]=$(modinfo -F srcversion $A) [B]=$(modinfo -F srcversion $B))
[ "$(cat /sys/kernel/kexec_crash_loaded)" = 1 ] || { say "kdump not armed"; exit 1; }
n=$(ls -d $L/t2-r[0-9]* 2>/dev/null | sed 's/.*t2-r//' | grep -E '^[0-9]+$' | sort -n | tail -1); N0=$((n + 1))
for i in $(seq $N0 $((N0 + 6))); do [ -e $L/t2-r$i ] && { say "t2-r$i exists"; exit 1; }; done
restore() {
	rm -f /lib/modules/$(uname -r)/updates/sunrpc.ko; depmod -a
	SUNRPC_KO=none ./swap-sunrpc.sh > $G/swap-restore.log 2>&1
	./settled.sh apply > $G/apply-restore.txt 2>&1
	say "back on the kernel's own sunrpc: $(cat /sys/module/sunrpc/srcversion), $(tail -1 $G/apply-restore.txt)"
}
arm() {
	local ko=$A; [ $1 = B ] && ko=$B
	SUNRPC_KO=$ko ./swap-sunrpc.sh > $G/swap-$2.log 2>&1
	./settled.sh apply > $G/apply-$2.txt 2>&1
	say "arm $1: sunrpc $(cat /sys/module/sunrpc/srcversion) (want ${SV[$1]}), discard $(cat /sys/module/sunrpc/parameters/svc_reply_tx_discard), $(tail -1 $G/apply-$2.txt)"
	[ "$(cat /sys/module/sunrpc/srcversion)" = "${SV[$1]}" ] || { say "arm $1 did not load; stop"; restore; exit 1; }
	tail -1 $G/apply-$2.txt | grep -q 'the settled setting' || { say "arm $1 not settled; stop"; restore; exit 1; }
}
reads() { awk '/^proc3 /{print $9}' /proc/net/rpc/nfsd; }
prof() {	# prof <arm> <n>
	local n=$2 O=$L/t2-r$2 D=/dev/shm/zc-s237-$2.data sp R dr
	mkdir -p $O
	(
		W=$O/run/wire-sec.tsv
		for i in $(seq 3000); do [ -f $W ] && [ $(wc -l < $W) -ge 25 ] && break; sleep 0.2; done
		perf record -q -N -a -g -e cycles -F 999 -o $D -- sleep 8 > /dev/null 2>&1 & pp=$!
		sleep 0.5; r0=$(reads); t0=$(date +%s.%N); sleep 8; r1=$(reads); t1=$(date +%s.%N)
		wait $pp
		echo "reads $((r1 - r0)) seconds $(echo "$t1 - $t0" | bc)" > $O/prof-window.txt
	) & sp=$!
	RUNTIME=55 ./read-check.sh $n > $G/t2-r$n.log 2>&1
	wait $sp
	R=$(awk '{print $2}' $O/prof-window.txt)
	perf script --kallsyms=/proc/kallsyms -i $D -F comm,cpu,ip,sym 2>/dev/null | awk -v reads=$R -v hz=999 -v out=$O -f ../FLAMEGRAPH/160-read-cost/stages.awk > $O/stages.txt
	rm -f $D
	[ -s $O/nfsd.folded ] && $FG/flamegraph.pl --title "t2-r$n server $1, READ pass" $O/nfsd.folded > $O/nfsd.svg 2>/dev/null
	dr=$(grep -h 'drives of' $O/run/drives.txt 2>/dev/null | sed 's/drives of \(.\) .*reading \([0-9.]* to [0-9.]*\).*/\1 \2/' | paste -sd',')
	say "$1 t2-r$n: $(grep 'read check' $G/t2-r$n.log | tail -1 | sed 's/.*read check: //') | drives $dr | $(head -1 $O/stages.txt | sed 's/.*samples: //') | mark $(awk '$NF == "svc_reply_tx_discard_mark" {print $1}' $O/leaf-nfsd.txt) us"
}
n=$N0
for a in A B A B; do arm $a $n; prof $a $n; n=$((n + 1)); done
./write-check.sh $n > $G/t2-r$n.log 2>&1; say "B: WRITE pass t2-r$n: $(grep 'write check' $G/t2-r$n.log | tail -1 | sed 's/.*write check: //')"; n=$((n + 1))
./read-check.sh $n > $G/t2-r$n.log 2>&1
dr=$(grep -h 'drives of' $L/t2-r$n/run/drives.txt 2>/dev/null | sed 's/drives of \(.\) .*reading \([0-9.]* to [0-9.]*\).*/\1 \2/' | paste -sd',')
say "B: READ pass t2-r$n: $(grep 'read check' $G/t2-r$n.log | tail -1 | sed 's/.*read check: //') | drives $dr"; n=$((n + 1))
./step.sh $G iops-$n ./settled-iops.sh run ../FLAMEGRAPH/108-4k-randread/nfs4k.sh $n:96 > $G/t2-r$n.log 2>&1
say "B: IOPS t2-r$n: $(grep -E "t2-r$n 4k" $G/t2-r$n.log | tail -1 | sed 's/^[0-9:]* //')"
restore
./settled.sh audit rest 2>&1 | tail -1
say "ab237 all done"
