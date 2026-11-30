#!/bin/bash
# ab-budget.sh: FLAMEGRAPH round 185, the rtc pass's receive budget
# (Mike, 24 November: "start round 185 with the receive budget A/B,
# 2+2", then "run the A/B with the two builds").  F is round 184's
# stackF, sunrpc EF5C (SVC_RTC_RECV_BUDGET 4); G and H are stackF with
# a sunrpc built from the same tree with the budget at 8 (C480) and 16
# (2F65), nothing else changed, their exports EF5C's.  Two runs each,
# in turns: t2-r1605 G, r1606 F, r1607 H, r1608 G, r1609 F, r1610 H,
# each round 175's profile-place.sh at settled-iops (RTC_SNAP=1).  No
# suite on G or H: rtc_e2e_pass_takes_next expects a budget of 4.  F
# is put back after, and stays in updates/ until Mike decides.
set -u
X=/home/serviceadmin/snitm/kernel/linux/NFSD_TCP_WRITE_ZEROCOPY/xeu-rig; cd "$X" || exit 1
. ./common.sh > /dev/null 2>&1
LD=/var/tmp/zc-run-logs/ab-budget-185; mkdir -p $LD
NSV=3B322B07C681FF4DDC51542 XSV=8082C5154EB3A88DD14CE37
F=/var/tmp/zc-run-logs/sunrpc-184-bvec/stackF FSV=EF5C4F276ACB7ADF5A4CCA3
G=/var/tmp/zc-run-logs/sunrpc-185-budget8/stack GSV=C48057F7887A1B2D085200A
H=/var/tmp/zc-run-logs/sunrpc-185-budget16/stack HSV=2F652B298E172EE79DACAE5
st() { ./step.sh $LD "$@"; }
say() { echo "$(date +%T) $*"; }
for n in $(seq 1605 1610); do [ -e $L/t2-r$n ] && { say "t2-r$n exists"; exit 1; }; done
[ "$(cat /sys/kernel/kexec_crash_loaded)" = 1 ] || { say "kdump not armed"; exit 1; }
[ "$(ss -Htn state established '( sport = :2049 )' | wc -l)" = 0 ] || { say "a client is connected"; exit 1; }
for s in F G H; do
	eval d=\$$s sv=\$${s}SV
	[ "$(modinfo -F srcversion $d/sunrpc.ko)" = $sv ] && [ "$(modinfo -F srcversion $d/nfsd.ko)" = $NSV ] ||
		{ say "stack $s is not sunrpc $sv"; exit 1; }
done
swapto() {	# swapto <F|G|H>: that stack into updates/, then the settled setting
	local d sv
	eval d=\$$1 sv=\$${1}SV
	[ "$(cat /sys/module/sunrpc/srcversion)" = $sv ] && return 0
	st install-$sv env STACK=$d SUNRPC_KO=none ./swap-sunrpc.sh
	st settled-$sv ./settled.sh apply
	./settled.sh audit rest 2>&1 | tail -1 | grep -q 'the settled setting' ||
		{ say "after the swap to $sv: $(./settled.sh audit rest 2>&1 | tail -1)"; return 1; }
	[ "$(cat /sys/module/sunrpc/srcversion)" = $sv ] && [ "$(cat /sys/module/nfsd/srcversion)" = $NSV ] ||
		{ say "running sunrpc $(cat /sys/module/sunrpc/srcversion), nfsd $(cat /sys/module/nfsd/srcversion)"; return 1; }
	say "running sunrpc $sv, nfsd $NSV; $(./settled.sh audit rest 2>&1 | tail -1)"
}
for r in 1605:G 1606:F 1607:H 1608:G 1609:F 1610:H; do
	n=${r%%:*} s=${r##*:}
	swapto $s || exit 1
	sv=$(cat /sys/module/sunrpc/srcversion)
	say "t2-r$n: $s, sunrpc $sv"
	RTC_SNAP=1 XFS_SV=$XSV SUNRPC_SV=$sv NFSD_SV=$NSV ../FLAMEGRAPH/175-xfs-ilock/profile-place.sh $n 1
	say "t2-r$n $s $(tail -1 $L/t2-r$n/rw.tsv)"
done
swapto F || exit 1
say "after: sunrpc $(cat /sys/module/sunrpc/srcversion), nfsd $(cat /sys/module/nfsd/srcversion); $(./settled.sh audit rest 2>&1 | tail -1)"
say "ab-budget all done"
