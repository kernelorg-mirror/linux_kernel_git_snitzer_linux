#!/bin/bash
# ab-readpass.sh: FLAMEGRAPH round 179, READ passes in turns on D9A1 and
# 3B32 (Mike, 23 November: "yes, run the alternating READ passes").
# t2-r1508, 3B32's READ pass, read 80.15 GB/s against D9A1's 82.43
# (t2-r1502), its drives at 99-100% busy reading 9.9 GB/s each and its
# rings 6 to 9 points busier.  t2-r1509 D9A1, r1510 3B32, r1511 D9A1,
# r1512 3B32, each read-check.sh beside sunrpc AC4A; each swap one
# step.sh step, then settled.sh apply.  3B32 stays in updates/.
set -u
X=/home/serviceadmin/snitm/kernel/linux/NFSD_TCP_WRITE_ZEROCOPY/xeu-rig; cd "$X" || exit 1
. ./common.sh > /dev/null 2>&1
LD=/var/tmp/zc-run-logs/ab-readpass-179; mkdir -p $LD
U=/lib/modules/$(uname -r)/updates
SSV=AC4AFEBE290C83ACFEC76D6
A=$L/nfsd-179-lend/nfsd/nfsd.ko ASV=D9A1137683A95197C33369A
B=$L/nfsd-179-file/nfsd/nfsd.ko BSV=3B322B07C681FF4DDC51542
EB=/sys/kernel/debug/nfsd/export_borrow
st() { ./step.sh $LD "$@"; }
say() { echo "$(date +%T) $*"; }
for n in 1509 1510 1511 1512; do [ -e $L/t2-r$n ] && { say "t2-r$n exists"; exit 1; }; done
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
for r in 1509:A 1510:B 1511:A 1512:B; do
	n=${r%%:*} s=${r##*:}
	swapto $s || exit 1
	say "t2-r$n: READ pass, nfsd $(cat /sys/module/nfsd/srcversion); before: $(cat $EB)"
	./read-check.sh $n
	say "t2-r$n $(grep -E '^server CPUs busy' $L/t2-r$n/run/summary.txt 2>/dev/null)"
	say "t2-r$n after: $(cat $EB)"
done
swapto B || exit 1
say "after: sunrpc $(cat /sys/module/sunrpc/srcversion), nfsd $(cat /sys/module/nfsd/srcversion); $(./settled.sh audit rest 2>&1 | tail -1)"
say "ab-readpass all done"
