#!/bin/bash
# ab-again.sh: FLAMEGRAPH round 184, an rtc pass taking the connection's
# next call itself instead of queueing its work item again (Mike, 24
# November: "go straight to the re-enqueue round").  B is round 182's
# stack with sunrpc FC56 (ab9210f950605: SVC_RTC_AGAIN, up to
# SVC_RTC_RECV_BUDGET 4 calls a pass); its exports are BEBF's, so the
# rest of the stack is the same.  A is round 182's stack (sunrpc BEBF).
# t2-r1577 B, r1578 A, ... r1582 A, each round 175's profile-place.sh at
# settled-iops (RTC_SNAP=1), round 182's parked.awk on its cycles
# record; then on B the WRITE pass (t2-r1583) and the READ pass
# (t2-r1584).  B stays in updates/ until Mike decides.  Each swap is
# one step.sh step, then settled.sh apply.
set -u
X=/home/serviceadmin/snitm/kernel/linux/NFSD_TCP_WRITE_ZEROCOPY/xeu-rig; cd "$X" || exit 1
. ./common.sh > /dev/null 2>&1
P=../FLAMEGRAPH/182-parked-count
LD=/var/tmp/zc-run-logs/ab-again-184; mkdir -p $LD
NSV=3B322B07C681FF4DDC51542 XSV=8082C5154EB3A88DD14CE37
A=/var/tmp/zc-run-logs/svcstack-550-182/stack ASV=BEBFD8311197657450651EA
B=/var/tmp/zc-run-logs/sunrpc-183-again/stackB BSV=FC56D9E8FBA1890A2C78E65
st() { ./step.sh $LD "$@"; }
say() { echo "$(date +%T) $*"; }
for n in $(seq 1577 1584); do [ -e $L/t2-r$n ] && { say "t2-r$n exists"; exit 1; }; done
[ "$(cat /sys/kernel/kexec_crash_loaded)" = 1 ] || { say "kdump not armed"; exit 1; }
[ "$(ss -Htn state established '( sport = :2049 )' | wc -l)" = 0 ] || { say "a client is connected"; exit 1; }
[ "$(modinfo -F srcversion $A/sunrpc.ko)" = $ASV ] && [ "$(modinfo -F srcversion $A/nfsd.ko)" = $NSV ] &&
	[ "$(modinfo -F srcversion $B/sunrpc.ko)" = $BSV ] && [ "$(modinfo -F srcversion $B/nfsd.ko)" = $NSV ] ||
	{ say "the stacks are not BEBF and FC56"; exit 1; }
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
}
for r in 1577:B 1578:A 1579:B 1580:A 1581:B 1582:A; do
	n=${r%%:*} s=${r##*:}
	swapto $s || exit 1
	sv=$(cat /sys/module/sunrpc/srcversion)
	say "t2-r$n: sunrpc $sv"
	RTC_SNAP=1 XFS_SV=$XSV SUNRPC_SV=$sv NFSD_SV=$NSV ../FLAMEGRAPH/175-xfs-ilock/profile-place.sh $n 1
	pk $n
	say "t2-r$n $(tail -1 $L/t2-r$n/rw.tsv)"
done
swapto B || exit 1
say "t2-r1583: WRITE pass, sunrpc $BSV"
./write-check.sh 1583
say "t2-r1584: READ pass, sunrpc $BSV"
./read-check.sh 1584
say "t2-r1584 $(grep -E '^drives of|^server CPUs busy' $L/t2-r1584/run/summary.txt 2>/dev/null | tr '\n' ' ')"
say "after: sunrpc $(cat /sys/module/sunrpc/srcversion), nfsd $(cat /sys/module/nfsd/srcversion); $(./settled.sh audit rest 2>&1 | tail -1)"
say "ab-again all done"
