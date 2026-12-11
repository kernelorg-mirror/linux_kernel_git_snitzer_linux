#!/bin/bash
# ab-readpass-stime.sh: FLAMEGRAPH round 180, READ passes in turns on
# AC4A and 5C3E.  5C3E's READ passes read 81.65 (t2-r1525, drives 10.1
# to 10.2) and 79.66 GB/s (t2-r1526, drives 9.8 to 9.9, rings 30 and
# 32%), below the 10.2 to 10.4 a drive Mike holds READs to; round 179's
# t2-r1508 read the same way on AC4A.  t2-r1527 AC4A, r1528 5C3E, r1529
# AC4A, r1530 5C3E, each read-check.sh beside nfsd 3B32; then AC4A in
# updates/ until Mike decides.  Each swap one step.sh step, then
# settled.sh apply.
set -u
X=/home/serviceadmin/snitm/kernel/linux/NFSD_TCP_WRITE_ZEROCOPY/xeu-rig; cd "$X" || exit 1
. ./common.sh > /dev/null 2>&1
LD=/var/tmp/zc-run-logs/ab-readpass-stime-180; mkdir -p $LD
U=/lib/modules/$(uname -r)/updates; NSV=3B322B07C681FF4DDC51542
A=$L/sunrpc-178-scanfix/sunrpc/sunrpc.ko ASV=AC4AFEBE290C83ACFEC76D6
B=$L/sunrpc-180-stime/sunrpc/sunrpc.ko BSV=5C3EB57139D50BC5C69EE53
st() { ./step.sh $LD "$@"; }
say() { echo "$(date +%T) $*"; }
for n in 1527 1528 1529 1530; do [ -e $L/t2-r$n ] && { say "t2-r$n exists"; exit 1; }; done
[ "$(cat /sys/kernel/kexec_crash_loaded)" = 1 ] || { say "kdump not armed"; exit 1; }
[ "$(ss -Htn state established '( sport = :2049 )' | wc -l)" = 0 ] || { say "a client is connected"; exit 1; }
[ "$(modinfo -F srcversion $A)" = $ASV ] && [ "$(modinfo -F srcversion $B)" = $BSV ] || { say "the built modules are not AC4A and 5C3E"; exit 1; }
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
for r in 1527:A 1528:B 1529:A 1530:B; do
	n=${r%%:*} s=${r##*:}
	swapto $s || exit 1
	say "t2-r$n: READ pass, sunrpc $(cat /sys/module/sunrpc/srcversion)"
	./read-check.sh $n
	say "t2-r$n $(grep -E '^drives of|^server CPUs busy' $L/t2-r$n/run/summary.txt 2>/dev/null | tr '\n' ' ')"
done
swapto A || exit 1
say "after: sunrpc $(cat /sys/module/sunrpc/srcversion), nfsd $(cat /sys/module/nfsd/srcversion); $(./settled.sh audit rest 2>&1 | tail -1)"
say "ab-readpass-stime all done"
