#!/bin/bash
# ab-lend.sh: FLAMEGRAPH round 179, the READ's shared references (Mike,
# 23 November: "yes, do the dentry and nfsd_file reference work").
# nfsd D9A1 (D9A1137683A95197C33369A, $L/nfsd-179-lend, built from
# c8e3694f4ce2e): FDC9's source with 9e7c5819e90de "NFSD: Lend a kept
# file handle's dentry without a reference" and 10810a4e82c2b "NFSD: Set
# an nfsd_file's LRU flags in nfsd_file_put() only when clear" (and the
# suites' changes, which run only under kunit).  A is FDC9, B is D9A1,
# beside sunrpc AC4A, the recycle at 1024: t2-r1497 B, r1498 A, r1499 B,
# r1500 A, each through round 175's profile-place.sh at settled-iops,
# the export borrow's counters before and after each; then the WRITE
# pass (t2-r1501) and the READ pass (t2-r1502) on D9A1, which stays in
# updates/.  Each swap is one step.sh step, then settled.sh apply.
set -u
X=/home/serviceadmin/snitm/kernel/linux/NFSD_TCP_WRITE_ZEROCOPY/xeu-rig; cd "$X" || exit 1
. ./common.sh > /dev/null 2>&1
LD=/var/tmp/zc-run-logs/ab-lend-179; mkdir -p $LD
U=/lib/modules/$(uname -r)/updates
SSV=AC4AFEBE290C83ACFEC76D6
A=$LD/nfsd-FDC9.ko ASV=FDC929E3275B75DD934AAAC
B=$L/nfsd-179-lend/nfsd/nfsd.ko BSV=D9A1137683A95197C33369A
EB=/sys/kernel/debug/nfsd/export_borrow
st() { ./step.sh $LD "$@"; }
say() { echo "$(date +%T) $*"; }
for n in 1497 1498 1499 1500 1501 1502; do [ -e $L/t2-r$n ] && { say "t2-r$n exists"; exit 1; }; done
[ "$(cat /sys/kernel/kexec_crash_loaded)" = 1 ] || { say "kdump not armed"; exit 1; }
[ "$(ss -Htn state established '( sport = :2049 )' | wc -l)" = 0 ] || { say "a client is connected"; exit 1; }
[ "$(modinfo -F srcversion $U/sunrpc.ko)" = $SSV ] || { say "updates/'s sunrpc is not $SSV"; exit 1; }
[ -e $A ] || { [ "$(modinfo -F srcversion $U/nfsd.ko)" = $ASV ] && cp $U/nfsd.ko $A && sync; }
[ "$(modinfo -F srcversion $A)" = $ASV ] && [ "$(modinfo -F srcversion $B)" = $BSV ] || { say "the modules are not FDC9 and D9A1"; exit 1; }
swapto() {	# swapto <A|B>: sunrpc AC4A and that nfsd into updates/, then the settled setting
	local ko sv
	[ $1 = A ] && { ko=$A; sv=$ASV; } || { ko=$B; sv=$BSV; }
	[ "$(cat /sys/module/nfsd/srcversion)" = $sv ] && return 0
	rm -rf $LD/stack; mkdir -p $LD/stack; cp $U/sunrpc.ko $LD/stack/; cp $ko $LD/stack/nfsd.ko; sync
	st install-$sv env STACK=$LD/stack SUNRPC_KO=none ./swap-sunrpc.sh
	st settled-$sv ./settled.sh apply
	./settled.sh audit rest 2>&1 | tail -1 | grep -q 'the settled setting' ||
		{ say "after the swap to $sv: $(./settled.sh audit rest 2>&1 | tail -1)"; return 1; }
	[ "$(cat /sys/module/sunrpc/srcversion)" = $SSV ] && [ "$(cat /sys/module/nfsd/srcversion)" = $sv ] ||
		{ say "running sunrpc $(cat /sys/module/sunrpc/srcversion), nfsd $(cat /sys/module/nfsd/srcversion)"; return 1; }
	say "running sunrpc $SSV, nfsd $sv; $(./settled.sh audit rest 2>&1 | tail -1)"
}
for r in 1497:B 1498:A 1499:B 1500:A; do
	n=${r%%:*} s=${r##*:}
	swapto $s || exit 1
	say "t2-r$n: nfsd $(cat /sys/module/nfsd/srcversion); before: $(cat $EB)"
	RTC_SNAP=1 SUNRPC_SV=$SSV NFSD_SV=$(cat /sys/module/nfsd/srcversion) ../FLAMEGRAPH/175-xfs-ilock/profile-place.sh $n 1
	say "t2-r$n after: $(cat $EB)"
done
swapto B || exit 1
say "t2-r1501: WRITE pass, nfsd $BSV; before: $(cat $EB)"
./write-check.sh 1501
say "t2-r1501 after: $(cat $EB)"
say "t2-r1502: READ pass, nfsd $BSV"
./read-check.sh 1502
say "t2-r1502 after: $(cat $EB)"
say "after: sunrpc $(cat /sys/module/sunrpc/srcversion), nfsd $(cat /sys/module/nfsd/srcversion); $(./settled.sh audit rest 2>&1 | tail -1)"
say "ab-lend all done"
