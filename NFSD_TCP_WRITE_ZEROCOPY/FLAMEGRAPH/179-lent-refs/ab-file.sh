#!/bin/bash
# ab-file.sh: FLAMEGRAPH round 179, the lent nfsd_file (Mike, 23
# November: "keep D9A1, and do \"2. Lend the nfsd_file too\"").  nfsd
# 3B32 (3B322B07C681FF4DDC51542, $L/nfsd-179-file, built from
# 7ceb4978df57f): D9A1 with 0a056a890ecfe "NFSD: Lend the open file kept
# with a lent dentry to a READ" (and the rtc suite's three cases).  A is
# D9A1, B is 3B32, beside sunrpc AC4A with the recycle at 1024: t2-r1503
# B, r1504 A, r1505 B, r1506 A, each through round 175's
# profile-place.sh at settled-iops, the export borrow's counters beside
# each; then the WRITE pass (t2-r1507) and the READ pass (t2-r1508) on
# 3B32, which stays in updates/.  Each swap is one step.sh step, then
# settled.sh apply.
set -u
X=/home/serviceadmin/snitm/kernel/linux/NFSD_TCP_WRITE_ZEROCOPY/xeu-rig; cd "$X" || exit 1
. ./common.sh > /dev/null 2>&1
LD=/var/tmp/zc-run-logs/ab-file-179; mkdir -p $LD
U=/lib/modules/$(uname -r)/updates
SSV=AC4AFEBE290C83ACFEC76D6
A=$L/nfsd-179-lend/nfsd/nfsd.ko ASV=D9A1137683A95197C33369A
B=$L/nfsd-179-file/nfsd/nfsd.ko BSV=3B322B07C681FF4DDC51542
EB=/sys/kernel/debug/nfsd/export_borrow
st() { ./step.sh $LD "$@"; }
say() { echo "$(date +%T) $*"; }
for n in 1503 1504 1505 1506 1507 1508; do [ -e $L/t2-r$n ] && { say "t2-r$n exists"; exit 1; }; done
[ "$(cat /sys/kernel/kexec_crash_loaded)" = 1 ] || { say "kdump not armed"; exit 1; }
[ "$(ss -Htn state established '( sport = :2049 )' | wc -l)" = 0 ] || { say "a client is connected"; exit 1; }
[ "$(modinfo -F srcversion $U/sunrpc.ko)" = $SSV ] || { say "updates/'s sunrpc is not $SSV"; exit 1; }
[ "$(modinfo -F srcversion $A)" = $ASV ] && [ "$(modinfo -F srcversion $B)" = $BSV ] || { say "the modules are not D9A1 and 3B32"; exit 1; }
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
for r in 1503:B 1504:A 1505:B 1506:A; do
	n=${r%%:*} s=${r##*:}
	swapto $s || exit 1
	say "t2-r$n: nfsd $(cat /sys/module/nfsd/srcversion); before: $(cat $EB)"
	RTC_SNAP=1 SUNRPC_SV=$SSV NFSD_SV=$(cat /sys/module/nfsd/srcversion) ../FLAMEGRAPH/175-xfs-ilock/profile-place.sh $n 1
	say "t2-r$n after: $(cat $EB)"
done
swapto B || exit 1
say "t2-r1507: WRITE pass, nfsd $BSV; before: $(cat $EB)"
./write-check.sh 1507
say "t2-r1507 after: $(cat $EB)"
say "t2-r1508: READ pass, nfsd $BSV"
./read-check.sh 1508
say "t2-r1508 after: $(cat $EB)"
say "after: sunrpc $(cat /sys/module/sunrpc/srcversion), nfsd $(cat /sys/module/nfsd/srcversion); $(./settled.sh audit rest 2>&1 | tail -1)"
say "ab-file all done"
