#!/bin/bash
# ab243.sh: FLAMEGRAPH round 243, the READ reply's skbs at 64 against
# 256 KiB (Mike, 2 December: "yes, start round 243 for the TSO size").
# xeu 472A (kmod-xsight Release 17 with
# xeu-raise-the-TSO-size-to-256-KiB-with-tso_max_size.patch as Patch16,
# built with build-kmod.sh into /var/tmp/zc-run-logs/xeu-243) lets the
# ports take TSO skbs up to 256 KiB; the ports' gso_max_size and
# gso_ipv4_max_size (settled.sh's GSO_MAX, EXP_GSO_MAX) pick the size,
# so both arms run on the same xeu.  In turn:
#   reload   xeu 472A from updates/ (one rmmod and modprobe, both ports
#            set up again as round 205, pinged)
#   verify   integrity at 256 KiB (verify243.sh: fio verify, clean and
#            with 0.05% loss); stop on any verify error
#   READ     passes 64K 256K 64K 256K, each with 8 s of the server's
#            profile from the load's 25th second and the bytes a TSO skb
#   IOPS     64K 256K 64K 256K, CPU a READ
#   WRITE    the WRITE pass at 256K
#   back     the kernel's own xeu 4FE2, updates/ as before, GSO 64 KiB
set -u
X=/home/serviceadmin/snitm/kernel/linux/NFSD_TCP_WRITE_ZEROCOPY/xeu-rig; cd "$X" || exit 1
. ./common.sh > /dev/null 2>&1
H=$(cd ../FLAMEGRAPH/243-tso-size && pwd)
FG=${FG:-/opt/FlameGraph}
G=$L/ab-243; mkdir -p $G
KO=$(find $L/xeu-243/kmod/x -name xeu.ko)
NEW=472A716266D88909837422C OLD=4FE2E7FF217385CDB5D4BB2 SUN=FEAD08D980F59D4267F27C2
U=/lib/modules/$(uname -r)/updates
BIG=262144
export EXP_XEU_RELEASE=17
say() { echo "$(date +%T) $*"; }
idle() { [ "$(ss -Htn state established '( sport = :2049 )' | wc -l)" = 0 ]; }
pings() { local r=0; for d in 192.168.1.106 192.168.0.106; do ping -c3 -W2 $d > /dev/null || { say "$d does not answer"; r=1; }; done; return $r; }
next() { n=$(ls -d $L/t2-r[0-9]* 2>/dev/null | sed 's/.*t2-r//' | grep -E '^[0-9]+$' | sort -n | tail -1); n=$((n + 1)); [ -e $L/t2-r$n ] && { say "t2-r$n exists"; back; exit 1; }; }
[ "$(cat /sys/kernel/kexec_crash_loaded)" = 1 ] || { say "kdump not armed"; exit 1; }
idle || { say "a client is connected"; exit 1; }
[ "$(cat /sys/module/xeu/srcversion)" = $OLD ] || { say "xeu is not $OLD"; exit 1; }
[ "$(modinfo -F srcversion $KO)" = $NEW ] || { say "the built xeu is not $NEW"; exit 1; }
[ "$(cat /sys/module/sunrpc/srcversion)" = $SUN ] || { say "sunrpc is not FEAD"; exit 1; }
[ -e $U/xeu.ko ] && { say "updates/ already has an xeu.ko"; exit 1; }
EXP_XEU_RELEASE= ./settled.sh audit rest 2>&1 | tail -1 | grep -q 'the settled setting' || { say "not settled"; exit 1; }
pings || exit 1
reload() {	# reload <tag>: xeu as modprobe finds it, both ports set up again
	idle || { say "NFS connections are up: no reload"; return 1; }
	./step.sh $G xeu-rmmod-$1 rmmod xeu || { say "rmmod xeu failed"; return 1; }
	./step.sh $G xeu-modprobe-$1 modprobe xeu || { say "modprobe xeu failed"; return 1; }
	sleep 10
	./step.sh $G port-a-$1 ./port-setup.sh enp161s0f0 0 > /dev/null || { say "port a's setup failed"; return 1; }
	./step.sh $G port-b-$1 ./port-setup.sh enp164s0f0 56 > /dev/null || { say "port b's setup failed"; return 1; }
	say "xeu $(cat /sys/module/xeu/srcversion); $(./settled.sh apply 2>&1 | tail -1)"
	pings || { say "a port is dead after the reload"; return 1; }
	say "both ports answer"
}
BACK=0
back() {
	[ $BACK = 1 ] && return; BACK=1
	say "back: the kernel's own xeu"
	./step.sh $G un-rm rm -f $U/xeu.ko
	./step.sh $G un-depmod depmod -a
	[ "$(cat /sys/module/xeu/srcversion)" != $OLD ] && reload stock
	unset EXP_XEU_RELEASE EXP_GSO_MAX
	./settled.sh apply > $G/apply-end.txt 2>&1
	say "xeu $(cat /sys/module/xeu/srcversion) (want $OLD), GSO $(ip -d link show ${PDEVS[a]} | grep -oE 'gso_ipv4_max_size [0-9]+'), updates/ $(ls -A $U | tr '\n' ' '); $(tail -1 $G/apply-end.txt)"
}
arm() {	# arm <gso> <n>
	export EXP_GSO_MAX=$1
	./settled.sh apply > $G/apply-$2.txt 2>&1
	[ "$(ip -d link show ${PDEVS[a]} | grep -oE 'gso_ipv4_max_size [0-9]+' | awk '{print $2}')" = $1 ] &&
		[ "$(ip -d link show ${PDEVS[b]} | grep -oE 'gso_ipv4_max_size [0-9]+' | awk '{print $2}')" = $1 ] ||
		{ say "the ports are not at GSO $1; stop"; back; exit 1; }
}
tso() { local t=0 b=0 d; for d in ${PDEVS[a]} ${PDEVS[b]}; do
		t=$((t + $(ethtool -S $d | awk '/ring_[0-9]+_tx_tso:/ {s += $2} END {print s + 0}')))
		b=$((b + $(cat /sys/class/net/$d/statistics/tx_bytes))); done; echo "$t $b"; }
reads() { awk '/^proc3 /{print $9}' /proc/net/rpc/nfsd; }
readprof() {	# readprof <gso>
	local s=$1 O D sp R dr
	next; O=$L/t2-r$n D=/dev/shm/zc-s243-$n.data; arm $s $n; mkdir -p $O
	(
		W=$O/run/wire-sec.tsv
		for i in $(seq 3000); do [ -f $W ] && [ $(wc -l < $W) -ge 25 ] && break; sleep 0.2; done
		perf record -q -N -a -g -e cycles -F 999 -o $D -- sleep 8 > /dev/null 2>&1 & pp=$!
		sleep 0.5; r0=$(reads); read t0 b0 <<< "$(tso)"; t0s=$(date +%s.%N); sleep 8; r1=$(reads); read t1 b1 <<< "$(tso)"; t1s=$(date +%s.%N)
		wait $pp
		echo "reads $((r1 - r0)) seconds $(echo "$t1s - $t0s" | bc)" > $O/prof-window.txt
		echo "tso $((t1 - t0)) bytes $((b1 - b0))" > $O/tso-window.txt
	) & sp=$!
	./read-check.sh $n > $G/t2-r$n.log 2>&1
	wait $sp
	R=$(awk '{print $2}' $O/prof-window.txt)
	perf script --kallsyms=/proc/kallsyms -i $D -F comm,cpu,ip,sym 2>/dev/null | awk -v reads=$R -v hz=999 -v out=$O -f ../FLAMEGRAPH/160-read-cost/stages.awk > $O/stages.txt
	rm -f $D
	for g in nfsd rings; do [ -s $O/$g.folded ] && $FG/flamegraph.pl --title "t2-r$n GSO $s $g, READ pass" $O/$g.folded > $O/$g.svg 2>/dev/null; done
	dr=$(grep -h 'drives of' $O/run/drives.txt 2>/dev/null | sed 's/drives of \(.\) .*reading \([0-9.]* to [0-9.]*\).*/\1 \2/' | paste -sd',')
	local tb; tb=$(awk -v r=$R '{printf "%.2f TSO skbs a READ, %.0f bytes each", r ? $2 / r : 0, $2 ? $4 / $2 : 0}' $O/tso-window.txt)
	say "GSO $s READ t2-r$n: $(grep 'read check' $G/t2-r$n.log | tail -1 | sed 's/.*read check: //') | drives $dr | $(head -1 $O/stages.txt | sed 's/.*samples: //') | $tb"
}
cpu() { echo "$1" | awk '{ for (i = 1; i <= NF; i++) { if ($i == "IOPS") m = $(i - 2); if ($i == "busy") { k++; if (k == 1) s = $(i + 1); if (k == 2) c = $(i + 1) } } sub("%", "", s); sub("%", "", c); printf "%.2f M IOPS, server %.2f us, client %.2f us of CPU a READ", m, s / 100 * 64 / m, c / 100 * 48 / m }'; }
iops() {	# iops <gso>
	local s=$1 line
	next; arm $s $n
	./step.sh $G iops-$n ./settled-iops.sh run ../FLAMEGRAPH/108-4k-randread/nfs4k.sh $n:96 > $G/t2-r$n.log 2>&1
	line=$(grep -E "t2-r$n 4k" $G/t2-r$n.log | tail -1)
	say "GSO $s IOPS t2-r$n: $(cpu "$line") | $(echo "$line" | grep -o 'p99[^|]*' | head -1) | $(echo "$line" | grep -o 'new kernel warnings [0-9]*')"
}

./step.sh $G in-cp cp $KO $U/xeu.ko || exit 1
./step.sh $G in-depmod depmod -a || exit 1
[ "$(modinfo -F srcversion xeu)" = $NEW ] || { say "modprobe would not load $NEW"; back; exit 1; }
reload tso || { back; exit 1; }
[ "$(cat /sys/module/xeu/srcversion)" = $NEW ] || { say "xeu $NEW is not loaded"; back; exit 1; }
say "tso_max_size: $(ip -d link show ${PDEVS[a]} | grep -oE 'tso_max_size [0-9]+'), $(ip -d link show ${PDEVS[b]} | grep -oE 'tso_max_size [0-9]+')"

next; arm $BIG $n
say "t2-r$n: integrity at GSO $BIG"
"$H/verify243.sh" $n > $G/t2-r$n.log 2>&1
grep -E 'clean read:|read-clean:|read-loss:|warnings' $L/t2-r$n/verify.txt | sed "s/^/  /"
grep -q 'read-loss: fio rc=0, verify errors 0' $L/t2-r$n/verify.txt &&
	grep -q 'read-clean: fio rc=0, verify errors 0' $L/t2-r$n/verify.txt &&
	grep -q 'kernel warnings since the first step: 0' $L/t2-r$n/verify.txt || { say "integrity failed: stopping"; back; exit 1; }

for s in 65536 $BIG 65536 $BIG; do readprof $s; done
for s in 65536 $BIG 65536 $BIG; do iops $s; done
next; arm $BIG $n
./write-check.sh $n > $G/t2-r$n.log 2>&1
say "GSO $BIG WRITE t2-r$n: $(grep 'write check' $G/t2-r$n.log | tail -1 | sed 's/.*write check: //')"
back
say "kernel warnings since the reload: $(dmesg | sed -n '/zc-step xeu-rmmod-tso: start/,$p' | grep -E 'WARNING:|BUG:|Oops' | grep -vc 'netpoll.c') (not counting netpoll's, the management port's)"
say "ab243 all done"
