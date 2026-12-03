#!/bin/bash
# iops-rbcount.sh: FLAMEGRAPH round 177, an A/B of rebalancing the rtc
# connections by count (Mike, 22 November: "yes, write option 1 after
# the profiled runs").  At settled-iops.sh (coalescing at 3, the
# rebalancer every 250 ms) the 96 connections sit one to five a CPU for
# a whole run and a drive's rate follows how crowded its mount's CPUs
# are; the rebalancer, comparing busy that reads 100% on every CPU with
# two or more, moves none.  8d133a8f23603 "SUNRPC: Rebalance rtc
# connections by count when busy cannot tell" adds
# svc_rtc_rebalance_count (default N).  Here: the sunrpc built from it
# into $L/sunrpc-177-rbcount (refused if an export's version differs,
# so updates/'s nfsd FDC9 loads as it is), the swap through step.sh,
# settled.sh apply; then t2-r1455 to r1460 through 174's iops.sh with
# svc_rtc_rebalance_count N Y N Y N Y, each with each drive's
# diskstats and interrupts a second and rtc_stats at the load's
# fourth, eighth and sixteenth seconds (the connections a CPU, the
# moves made); the switch back to N (also by a trap); then the WRITE
# and READ passes at the settled setting as t2-r1461 and r1462.  The
# new sunrpc is left in updates/, its switch at N.
set -u
X=/home/serviceadmin/snitm/kernel/linux/NFSD_TCP_WRITE_ZEROCOPY/xeu-rig; cd "$X" || exit 1
. ./common.sh > /dev/null 2>&1
B=$L/sunrpc-177-rbcount; LD=/var/tmp/zc-run-logs/iops-rbcount-177; mkdir -p $LD
U=/lib/modules/$(uname -r)/updates; NSV=FDC929E3275B75DD934AAAC
RS=/sys/kernel/debug/nfsd/rtc_stats
SW=/sys/module/sunrpc/parameters/svc_rtc_rebalance_count
st() { ./step.sh $LD "$@"; }
say() { echo "$(date +%T) $*"; }
for n in $(seq 1455 1462); do [ -e $L/t2-r$n ] && { say "t2-r$n exists"; exit 1; }; done
[ "$(git -C ../.. log -1 --format=%h --abbrev=13 -- net/sunrpc)" = 8d133a8f23603 ] || { say "net/sunrpc's last commit is not 8d133a8f23603"; exit 1; }
[ -z "$(git -C ../.. status --porcelain -- net/sunrpc include/linux/sunrpc)" ] || { say "uncommitted changes in sunrpc"; exit 1; }
[ "$(cat /sys/kernel/kexec_crash_loaded)" = 1 ] || { say "kdump not armed"; exit 1; }
[ "$(ss -Htn state established '( sport = :2049 )' | wc -l)" = 0 ] || { say "a client is connected"; exit 1; }
[ "$(modinfo -F srcversion $U/nfsd.ko)" = $NSV ] || { say "updates/'s nfsd is not $NSV"; exit 1; }
st build ./build-sunrpc.sh $B || { say "build failed"; exit 1; }
grep -q "with another version in the new one: 0; missing from it: 0" $LD/build.out || { say "exports differ: $(tail -1 $LD/build.out)"; exit 1; }
SV=$(modinfo -F srcversion $B/sunrpc/sunrpc.ko); say "built sunrpc $SV"
rm -rf $LD/stack; mkdir -p $LD/stack; cp $B/sunrpc/sunrpc.ko $U/nfsd.ko $LD/stack/; sync
st install env STACK=$LD/stack SUNRPC_KO=none ./swap-sunrpc.sh
st settled ./settled.sh apply
[ "$(cat /sys/module/sunrpc/srcversion)" = $SV ] && [ "$(cat /sys/module/nfsd/srcversion)" = $NSV ] ||
	{ say "running sunrpc $(cat /sys/module/sunrpc/srcversion), nfsd $(cat /sys/module/nfsd/srcversion)"; exit 1; }
[ -w $SW ] || { say "no $SW"; exit 1; }
trap 'echo N > $SW 2>/dev/null; say "exit: svc_rtc_rebalance_count $(cat $SW 2>/dev/null)"' EXIT
say "installed: sunrpc $SV, nfsd $NSV, svc_rtc_rebalance_count $(cat $SW); $(./settled.sh audit rest 2>&1 | tail -1)"
waitsec() { local W=$1 s=$2; until [ -f $W ] && [ $(wc -l < $W) -ge $s ]; do sleep 0.2; done; }
samples() {	# samples <n>: diskstats, interrupts, rtc_stats
	local O=$L/t2-r$1 W=$L/t2-r$1/run/wire-sec.tsv i
	waitsec $W 2; mkdir -p $O/conn
	for i in $(seq 24); do
		[ $i = 3 ] && cat $RS > $O/conn/rtc-s4.txt
		[ $i = 7 ] && cat $RS > $O/conn/rtc-s8.txt
		[ $i = 15 ] && cat $RS > $O/conn/rtc-s16.txt
		echo "t $(date +%s.%N)"; awk '$3 ~ /^nvme[0-7]n1$/' /proc/diskstats
		echo "t $(date +%s.%N)" >&3; grep -E ' nvme[0-7]q[0-9]+$' /proc/interrupts >&3; cat /proc/softirqs >&3
		sleep 1
	done > $O/conn/diskstats.txt 3> $O/conn/irq.txt
}
hist() {	# hist <rtc file>: CPUs holding 1, 2, ... connections; moves so far
	awk '$1=="conn"{n[$4]++} $1=="rebalanced"{r=$2} END{for(c in n) h[n[c]]++; for(k=1;k<=8;k++) printf "%d ", h[k]+0; printf "| rebalanced %s", r}' $1
}
ab=N
for n in $(seq 1455 1460); do
	echo $ab > $SW; [ "$(cat $SW)" = $ab ] || { say "svc_rtc_rebalance_count not $ab"; exit 1; }
	say "t2-r$n is svc_rtc_rebalance_count $ab"
	samples $n & sp=$!
	../FLAMEGRAPH/174-kernel-ee747d2/iops.sh $n
	wait $sp
	for t in s4 s8 s16; do echo "  $t: CPUs holding 1..8: $(hist $L/t2-r$n/conn/rtc-$t.txt)"; done
	[ $ab = N ] && ab=Y || ab=N
done
echo N > $SW; say "svc_rtc_rebalance_count $(cat $SW); the passes"
./write-check.sh 1461
./read-check.sh 1462
say "after: sunrpc $(cat /sys/module/sunrpc/srcversion), nfsd $(cat /sys/module/nfsd/srcversion), svc_rtc_rebalance_count $(cat $SW); $(./settled.sh audit rest 2>&1 | tail -1)"
say "iops-rbcount all done"
