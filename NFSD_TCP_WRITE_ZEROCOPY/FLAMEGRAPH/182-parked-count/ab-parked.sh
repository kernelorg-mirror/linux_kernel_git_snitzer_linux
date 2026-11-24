#!/bin/bash
# ab-parked.sh: FLAMEGRAPH round 182, the parked count on the CPUs'
# free-list shards against the percpu_counter (Mike, 24 November: "yes,
# run the KUnit suite first then the A/B").  B is build-svcstack.sh's
# stack from 69663cadec80c ($L/svcstack-182-parked/stack: sunrpc BEBF
# with 52c001572229d, each CPU's free list on a line of its own, and
# b405fb48c42fa, the parked count on those lines; nfsd 3B32's source and
# the rest of the stack built against it).  A is the stack before,
# sunrpc 5C3E and nfsd 3B32, as kunit-svcrtc.sh kept it.  Waits for
# kunit-svcrtc.sh's last line.  t2-r1560 B, r1561 A, ... r1567 A, each
# round 175's profile-place.sh at settled-iops, parked.awk on its cycles
# record ($L/t2-r<n>/parked-cycles.txt); then on B the WRITE pass
# (t2-r1568), the READ pass (t2-r1569) and profile-parked.sh's run with
# the miss record (t2-r1570); then A and profile-parked.sh on it
# (t2-r1571).  A stays in updates/ until Mike decides.  Each swap is one
# step.sh step, then settled.sh apply.
set -u
X=/home/serviceadmin/snitm/kernel/linux/NFSD_TCP_WRITE_ZEROCOPY/xeu-rig; cd "$X" || exit 1
. ./common.sh > /dev/null 2>&1
P=../FLAMEGRAPH/182-parked-count
LD=/var/tmp/zc-run-logs/ab-parked-182; mkdir -p $LD
U=/lib/modules/$(uname -r)/updates; NSV=3B322B07C681FF4DDC51542
A=/var/tmp/zc-run-logs/kunit-svcrtc-182/stackA ASV=5C3EB57139D50BC5C69EE53
B=/var/tmp/zc-run-logs/svcstack-182-parked/stack BSV=BEBFD8311197657450651EA
st() { ./step.sh $LD "$@"; }
say() { echo "$(date +%T) $*"; }
until grep -q 'kunit-svcrtc-182 done' $L/kunit-svcrtc-182.out 2>/dev/null; do sleep 10; done
for n in $(seq 1560 1571); do [ -e $L/t2-r$n ] && { say "t2-r$n exists"; exit 1; }; done
[ "$(cat /sys/kernel/kexec_crash_loaded)" = 1 ] || { say "kdump not armed"; exit 1; }
[ "$(ss -Htn state established '( sport = :2049 )' | wc -l)" = 0 ] || { say "a client is connected"; exit 1; }
[ "$(modinfo -F srcversion $A/sunrpc.ko)" = $ASV ] && [ "$(modinfo -F srcversion $A/nfsd.ko)" = $NSV ] &&
	[ "$(modinfo -F srcversion $B/sunrpc.ko)" = $BSV ] || { say "the stacks are not 5C3E and BEBF"; exit 1; }
swapto() {	# swapto <A|B>: that stack into updates/, then the settled setting
	local d sv
	[ $1 = A ] && { d=$A; sv=$ASV; } || { d=$B; sv=$BSV; }
	[ "$(cat /sys/module/sunrpc/srcversion)" = $sv ] && return 0
	st install-$sv env STACK=$d SUNRPC_KO=none ./swap-sunrpc.sh
	st settled-$sv ./settled.sh apply
	./settled.sh audit rest 2>&1 | tail -1 | grep -q 'the settled setting' ||
		{ say "after the swap to $sv: $(./settled.sh audit rest 2>&1 | tail -1)"; return 1; }
	[ "$(cat /sys/module/sunrpc/srcversion)" = $sv ] && [ "$(cat /sys/module/nfsd/srcversion)" = $NSV ] ||
		{ say "running sunrpc $(cat /sys/module/sunrpc/srcversion), nfsd $(cat /sys/module/nfsd/srcversion)"; return 1; }
	say "running sunrpc $sv, nfsd $NSV; $(./settled.sh audit rest 2>&1 | tail -1)"
}
pk() {	# pk <n>: the parked count and the shard from the run's cycles record
	local O=$L/t2-r$1 R
	R=$(awk '{print $2}' $O/prof-window.txt)
	perf script --kallsyms=/proc/kallsyms -i /dev/shm/zc-s160-$1.data -F comm,cpu,event,ip,sym 2>/dev/null |
		awk -v reads=$R -v hz=999 -f $P/parked.awk > $O/parked-cycles.txt
	say "t2-r$1 us a READ: $(awk '/counter svc_rtc_after_process$/ {p=$1} /counter svc_rtc_unpark$/ {u=$1}
		/shard __lwq_dequeue < svc_rtc_fast$/ {q=$1} /own svc_rtc_after_process$/ {o=$1} /own svc_rtc_unpark$/ {v=$1}
		END {printf "park %.4f unpark %.4f dequeue %.4f after_process %.4f unpark own %.4f", p, u, q, o, v}' $O/parked-cycles.txt)"
}
for r in 1560:B 1561:A 1562:B 1563:A 1564:B 1565:A 1566:B 1567:A; do
	n=${r%%:*} s=${r##*:}
	swapto $s || exit 1
	sv=$(cat /sys/module/sunrpc/srcversion)
	say "t2-r$n: sunrpc $sv"
	RTC_SNAP=1 SUNRPC_SV=$sv NFSD_SV=$NSV ../FLAMEGRAPH/175-xfs-ilock/profile-place.sh $n 1
	pk $n
done
swapto B || exit 1
say "t2-r1568: WRITE pass, sunrpc $BSV"
./write-check.sh 1568
say "t2-r1569: READ pass, sunrpc $BSV"
./read-check.sh 1569
say "t2-r1569 $(grep -E '^drives of|^server CPUs busy' $L/t2-r1569/run/summary.txt 2>/dev/null | tr '\n' ' ')"
$P/profile-parked.sh 1570 1
swapto A || exit 1
$P/profile-parked.sh 1571 1
say "after: sunrpc $(cat /sys/module/sunrpc/srcversion), nfsd $(cat /sys/module/nfsd/srcversion); $(./settled.sh audit rest 2>&1 | tail -1)"
say "ab-parked all done"
