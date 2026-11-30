#!/bin/bash
# settle-stime.sh: FLAMEGRAPH round 180, rq_stime kept and the two
# parked-count commits reverted (Mike, 23 November: "keep rq_stime and
# drop the two parked-count commits ... lets test with them reverted.
# we'll settle that").  sunrpc 5C3E (5C3EB57139D50BC5C69EE53,
# $L/sunrpc-180-stime, built from e57fe55efa679: AC4A's source with
# eeec02ae6659b only) beside nfsd 3B32: the WRITE pass t2-r1524 and the
# READ pass t2-r1525, and 5C3E stays in updates/ if both pass; otherwise
# AC4A goes back.  Each swap is one step.sh step, then settled.sh apply.
set -u
X=/home/serviceadmin/snitm/kernel/linux/NFSD_TCP_WRITE_ZEROCOPY/xeu-rig; cd "$X" || exit 1
. ./common.sh > /dev/null 2>&1
LD=/var/tmp/zc-run-logs/settle-stime-180; mkdir -p $LD
U=/lib/modules/$(uname -r)/updates; NSV=3B322B07C681FF4DDC51542
A=$L/sunrpc-178-scanfix/sunrpc/sunrpc.ko ASV=AC4AFEBE290C83ACFEC76D6
B=$L/sunrpc-180-stime/sunrpc/sunrpc.ko BSV=5C3EB57139D50BC5C69EE53
st() { ./step.sh $LD "$@"; }
say() { echo "$(date +%T) $*"; }
for n in 1524 1525; do [ -e $L/t2-r$n ] && { say "t2-r$n exists"; exit 1; }; done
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
swapto B || exit 1
say "t2-r1524: WRITE pass, sunrpc $BSV"
./write-check.sh 1524 | tee $LD/write.txt
say "t2-r1525: READ pass, sunrpc $BSV"
./read-check.sh 1525 | tee $LD/read.txt
say "t2-r1525 $(grep -E '^drives of|^server CPUs busy' $L/t2-r1525/run/summary.txt 2>/dev/null | tr '\n' ' ')"
if grep -q 'write check: PASS' $LD/write.txt && grep -q 'read check: PASS' $LD/read.txt; then
	say "both passes PASS: sunrpc $BSV stays in updates/"
else
	say "a pass did not PASS: AC4A goes back"
	swapto A || exit 1
fi
say "after: sunrpc $(cat /sys/module/sunrpc/srcversion), nfsd $(cat /sys/module/nfsd/srcversion); $(./settled.sh audit rest 2>&1 | tail -1)"
say "settle-stime all done"
