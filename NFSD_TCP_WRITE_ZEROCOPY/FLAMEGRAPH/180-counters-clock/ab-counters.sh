#!/bin/bash
# ab-counters.sh: FLAMEGRAPH round 180, the counters and the clock (Mike,
# 23 November: "yes, do our two and fold in rq_stime too").  B is sunrpc
# 60CB (60CB9D745CEEB736E0FF2AB, $L/sunrpc-180-counters, built from
# eeec02ae6659b): AC4A with d57751ef30a70 (the parked ceiling checked
# only when the pool can reach it), f513ed2f9167d (the parked high
# water taken only at a fold) and eeec02ae6659b (an rtc call's rq_stime
# only while svc_stats_latency is traced); its exports are AC4A's.  A is
# AC4A, $L/sunrpc-178-scanfix.  nfsd 3B32 beside both.  t2-r1514 B,
# r1515 A, r1516 B, r1517 A, r1518 B, r1519 A, r1520 B, r1521 A, each
# through round 175's profile-place.sh at settled-iops; then the WRITE
# pass (t2-r1522) and the READ pass (t2-r1523) on B; then A back in
# updates/ until Mike decides.  Each swap is one step.sh step, then
# settled.sh apply.
set -u
X=/home/serviceadmin/snitm/kernel/linux/NFSD_TCP_WRITE_ZEROCOPY/xeu-rig; cd "$X" || exit 1
. ./common.sh > /dev/null 2>&1
LD=/var/tmp/zc-run-logs/ab-counters-180; mkdir -p $LD
U=/lib/modules/$(uname -r)/updates; NSV=3B322B07C681FF4DDC51542
A=$L/sunrpc-178-scanfix/sunrpc/sunrpc.ko ASV=AC4AFEBE290C83ACFEC76D6
B=$L/sunrpc-180-counters/sunrpc/sunrpc.ko BSV=60CB9D745CEEB736E0FF2AB
st() { ./step.sh $LD "$@"; }
say() { echo "$(date +%T) $*"; }
for n in $(seq 1514 1523); do [ -e $L/t2-r$n ] && { say "t2-r$n exists"; exit 1; }; done
[ "$(cat /sys/kernel/kexec_crash_loaded)" = 1 ] || { say "kdump not armed"; exit 1; }
[ "$(ss -Htn state established '( sport = :2049 )' | wc -l)" = 0 ] || { say "a client is connected"; exit 1; }
[ "$(modinfo -F srcversion $A)" = $ASV ] && [ "$(modinfo -F srcversion $B)" = $BSV ] || { say "the built modules are not AC4A and 60CB"; exit 1; }
[ "$(modinfo -F srcversion $U/nfsd.ko)" = $NSV ] || { say "updates/'s nfsd is not $NSV"; exit 1; }
cp $U/nfsd.ko $LD/nfsd.ko; sync
swapto() {	# swapto <A|B>: that sunrpc and nfsd 3B32 into updates/, then the settled setting
	local ko sv
	[ $1 = A ] && { ko=$A; sv=$ASV; } || { ko=$B; sv=$BSV; }
	[ "$(cat /sys/module/sunrpc/srcversion)" = $sv ] && return 0
	rm -rf $LD/stack; mkdir -p $LD/stack; cp $ko $LD/nfsd.ko $LD/stack/; sync
	st install-$sv env STACK=$LD/stack SUNRPC_KO=none ./swap-sunrpc.sh
	st settled-$sv ./settled.sh apply
	./settled.sh audit rest 2>&1 | tail -1 | grep -q 'the settled setting' ||
		{ say "after the swap to $sv: $(./settled.sh audit rest 2>&1 | tail -1)"; return 1; }
	[ "$(cat /sys/module/sunrpc/srcversion)" = $sv ] && [ "$(cat /sys/module/nfsd/srcversion)" = $NSV ] ||
		{ say "running sunrpc $(cat /sys/module/sunrpc/srcversion), nfsd $(cat /sys/module/nfsd/srcversion)"; return 1; }
	say "running sunrpc $sv, nfsd $NSV; $(./settled.sh audit rest 2>&1 | tail -1)"
}
for r in 1514:B 1515:A 1516:B 1517:A 1518:B 1519:A 1520:B 1521:A; do
	n=${r%%:*} s=${r##*:}
	swapto $s || exit 1
	sv=$(cat /sys/module/sunrpc/srcversion)
	say "t2-r$n: sunrpc $sv"
	RTC_SNAP=1 SUNRPC_SV=$sv NFSD_SV=$NSV ../FLAMEGRAPH/175-xfs-ilock/profile-place.sh $n 1
done
swapto B || exit 1
say "t2-r1522: WRITE pass, sunrpc $BSV"
./write-check.sh 1522
say "t2-r1523: READ pass, sunrpc $BSV"
./read-check.sh 1523
say "t2-r1523 $(grep -E '^drives of|^server CPUs busy' $L/t2-r1523/run/summary.txt 2>/dev/null | tr '\n' ' ')"
swapto A || exit 1
say "after: sunrpc $(cat /sys/module/sunrpc/srcversion), nfsd $(cat /sys/module/nfsd/srcversion); $(./settled.sh audit rest 2>&1 | tail -1)"
say "ab-counters all done"
