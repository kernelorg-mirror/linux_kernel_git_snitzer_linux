#!/bin/bash
# ab-drain.sh: FLAMEGRAPH round 184, the fixed loop (Mike, 24 November:
# "Fix, then A/B", "have the A/B be 2+2 not 3+3").  C is round 182's
# stack with sunrpc DD0C (79b7fb0f81bb3 on ab9210f950605: the pass
# drains its sends before it takes the next call); its exports are
# BEBF's.  A is round 182's stack (sunrpc BEBF).  First C into updates/
# and the svc_rtc suite on it (kunit-svcrtc.sh, LD=kunit-svcrtc-184-dd0c):
# the A/B runs only if all 47 pass.  Then t2-r1585 C, r1586 A, r1587 C,
# r1588 A, each round 175's profile-place.sh at settled-iops
# (RTC_SNAP=1); then on C the WRITE pass (t2-r1589) and the READ pass
# (t2-r1590).  C stays in updates/ until Mike decides.
set -u
X=/home/serviceadmin/snitm/kernel/linux/NFSD_TCP_WRITE_ZEROCOPY/xeu-rig; cd "$X" || exit 1
. ./common.sh > /dev/null 2>&1
P=../FLAMEGRAPH/182-parked-count
LD=/var/tmp/zc-run-logs/ab-drain-184; mkdir -p $LD
NSV=3B322B07C681FF4DDC51542 XSV=8082C5154EB3A88DD14CE37
A=/var/tmp/zc-run-logs/svcstack-550-182/stack ASV=BEBFD8311197657450651EA
B=/var/tmp/zc-run-logs/sunrpc-184-drain/stackC BSV=DD0C557FD6731C2D39E3B9C
st() { ./step.sh $LD "$@"; }
say() { echo "$(date +%T) $*"; }
for n in $(seq 1585 1590); do [ -e $L/t2-r$n ] && { say "t2-r$n exists"; exit 1; }; done
[ "$(cat /sys/kernel/kexec_crash_loaded)" = 1 ] || { say "kdump not armed"; exit 1; }
[ "$(ss -Htn state established '( sport = :2049 )' | wc -l)" = 0 ] || { say "a client is connected"; exit 1; }
[ "$(modinfo -F srcversion $A/sunrpc.ko)" = $ASV ] && [ "$(modinfo -F srcversion $A/nfsd.ko)" = $NSV ] &&
	[ "$(modinfo -F srcversion $B/sunrpc.ko)" = $BSV ] && [ "$(modinfo -F srcversion $B/nfsd.ko)" = $NSV ] ||
	{ say "the stacks are not BEBF and DD0C"; exit 1; }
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
swapto B || exit 1
K=/var/tmp/zc-run-logs/kunit-svcrtc-184-dd0c.out
# SUITE=skip: the suite already ran on this C (13:50, 47 of 47; its one
# kernel warning xsl_emi's netconsole burst on enaxsl1i0, as in round
# 106), so only the A/B and the passes run.
if [ "${SUITE:-}" != skip ]; then
LD=/var/tmp/zc-run-logs/kunit-svcrtc-184-dd0c SR=/var/tmp/zc-run-logs/sunrpc-184-drain/sunrpc BSV=$BSV \
	../FLAMEGRAPH/184-recv-again/kunit-svcrtc.sh > $K 2>&1
say "suite: $(grep -E '^# sunrpc_svc_rtc:|^not ok [0-9]+ rtc|kernel warnings since' $K | tr '\n' ' ')"
grep -q '^# sunrpc_svc_rtc: pass:47 fail:0 skip:0 total:47' $K || { say "the suite did not pass 47 of 47: no A/B"; exit 1; }
grep -q 'kernel warnings since the first step: 0' $K || { say "the suite left kernel warnings: no A/B"; exit 1; }
./settled.sh audit rest 2>&1 | tail -1 | grep -q 'the settled setting' ||
	{ say "after the suite: $(./settled.sh audit rest 2>&1 | tail -1)"; exit 1; }
fi
for r in 1585:B 1586:A 1587:B 1588:A; do
	n=${r%%:*} s=${r##*:}
	swapto $s || exit 1
	sv=$(cat /sys/module/sunrpc/srcversion)
	say "t2-r$n: sunrpc $sv"
	RTC_SNAP=1 XFS_SV=$XSV SUNRPC_SV=$sv NFSD_SV=$NSV ../FLAMEGRAPH/175-xfs-ilock/profile-place.sh $n 1
	pk $n
	say "t2-r$n $(tail -1 $L/t2-r$n/rw.tsv)"
done
swapto B || exit 1
say "t2-r1589: WRITE pass, sunrpc $BSV"
./write-check.sh 1589
say "t2-r1590: READ pass, sunrpc $BSV"
./read-check.sh 1590
say "t2-r1590 $(grep -E '^drives of|^server CPUs busy' $L/t2-r1590/run/summary.txt 2>/dev/null | tr '\n' ' ')"
say "after: sunrpc $(cat /sys/module/sunrpc/srcversion), nfsd $(cat /sys/module/nfsd/srcversion); $(./settled.sh audit rest 2>&1 | tail -1)"
say "ab-drain all done"
