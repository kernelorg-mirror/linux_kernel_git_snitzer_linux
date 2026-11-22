#!/bin/bash
# ab-parked.sh: FLAMEGRAPH round 176, are round 175's last IOPS runs slow
# for the parked-count fix or for the boot? (Mike, 22 November: "it does
# concern me that the last IOPS runs weren't consistent with what we had
# been seeing more recently with 3.75 to 3.80").  t2-r1382 to r1387, on
# sunrpc AAC8... (before 680f709896fa2 and 8f01273f6cefd), read 3.72 to
# 3.81 M on the boot before this one; t2-r1390 to r1392, on AE79... (with
# them), 3.44 to 3.64 on this boot, after two crashes in svc_rtc_kunit.
# Six IOPS runs on this boot, A (AAC8) and B (AE79) in turns, each after
# its own swap-sunrpc.sh STACK= of that sunrpc with updates/'s nfsd FDC9...
# and settled.sh apply, so both arms come from a fresh load: t2-r1396
# (A), r1397 (B), ... r1401 (B), with round 174's iops.sh.  B (AE79) is
# left in updates/.  Every swap through step.sh.
set -u
X=/home/serviceadmin/snitm/kernel/linux/NFSD_TCP_WRITE_ZEROCOPY/xeu-rig; cd "$X" || exit 1
. ./common.sh > /dev/null 2>&1
LD=/var/tmp/zc-run-logs/ab-parked-176; mkdir -p $LD
NK=/var/tmp/zc-run-logs/updates-546-before-parked-fix/nfsd.ko; NSV=FDC929E3275B75DD934AAAC
declare -A KO=([A]=/var/tmp/zc-run-logs/updates-546-before-parked-fix/sunrpc.ko [B]=/var/tmp/zc-run-logs/sunrpc-parked-fix/sunrpc/sunrpc.ko)
declare -A SV=([A]=AAC8D247BDF5AB573764F3A [B]=AE79328B434B82A375A342A)
st() { ./step.sh $LD "$@"; }
say() { echo "$(date +%T) $*"; }
for n in $(seq 1396 1401); do [ -e $L/t2-r$n ] && { say "t2-r$n exists"; exit 1; }; done
[ "$(cat /sys/kernel/kexec_crash_loaded)" = 1 ] || { say "kdump not armed"; exit 1; }
[ "$(ss -Htn state established '( sport = :2049 )' | wc -l)" = 0 ] || { say "a client is connected"; exit 1; }
[ "$(modinfo -F srcversion $NK)" = $NSV ] || { say "$NK is not $NSV"; exit 1; }
for a in A B; do
	[ "$(modinfo -F srcversion ${KO[$a]})" = ${SV[$a]} ] || { say "${KO[$a]} is not ${SV[$a]}"; exit 1; }
	rm -rf $LD/stack-$a; mkdir -p $LD/stack-$a; cp ${KO[$a]} $NK $LD/stack-$a/
done
sync
a=A
for n in $(seq 1396 1401); do
	st swap-$n-$a env STACK=$LD/stack-$a SUNRPC_KO=none ./swap-sunrpc.sh
	st settled-$n ./settled.sh apply
	[ "$(cat /sys/module/sunrpc/srcversion)" = ${SV[$a]} ] && [ "$(cat /sys/module/nfsd/srcversion)" = $NSV ] ||
		{ say "running sunrpc $(cat /sys/module/sunrpc/srcversion), nfsd $(cat /sys/module/nfsd/srcversion), not arm $a"; exit 1; }
	say "arm $a: sunrpc ${SV[$a]}; $(./settled.sh audit rest 2>&1 | tail -1)"
	../FLAMEGRAPH/174-kernel-ee747d2/iops.sh $n
	[ $a = A ] && a=B || a=A
done
say "ab-parked all done"
