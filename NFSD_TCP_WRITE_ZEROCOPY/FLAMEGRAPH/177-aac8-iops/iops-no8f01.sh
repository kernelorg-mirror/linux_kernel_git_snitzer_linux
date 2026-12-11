#!/bin/bash
# iops-no8f01.sh: FLAMEGRAPH round 177, sunrpc from the tip without
# 8f01273f6cefd ("SUNRPC: Raise the rtc pool's high water from the
# growth's exact count") and three IOPS runs on it (Mike, 22 November:
# "if AAC8 holds, build without 8f01273f6cefd and run 3 IOPS").  The
# source is the worktree /var/tmp/zc-run-logs/wt-177-no-8f01 (sparse,
# detached at a158e50b44e5c: the tip 040b68d34fa8b with 8f01273f6cefd
# reverted, so 680f709896fa2 stays), built with its own
# build-sunrpc.sh into $L/sunrpc-177-no8f01.  Through step.sh: the
# build (refused if any export's version differs, so nfsd FDC9... loads
# as it is), the swap with swap-sunrpc.sh STACK= (that sunrpc and
# updates/'s nfsd), settled.sh apply.  Then round 174's iops.sh,
# t2-r1400 to r1402.  The new sunrpc is left in updates/; AAC8's is in
# /var/tmp/zc-run-logs/updates-546-before-parked-fix/.
set -u
X=/home/serviceadmin/snitm/kernel/linux/NFSD_TCP_WRITE_ZEROCOPY/xeu-rig; cd "$X" || exit 1
. ./common.sh > /dev/null 2>&1
W=/var/tmp/zc-run-logs/wt-177-no-8f01; B=$L/sunrpc-177-no8f01
LD=/var/tmp/zc-run-logs/iops-no8f01-177; mkdir -p $LD
U=/lib/modules/$(uname -r)/updates; NSV=FDC929E3275B75DD934AAAC
st() { ./step.sh $LD "$@"; }
say() { echo "$(date +%T) $*"; }
for n in 1400 1401 1402; do [ -e $L/t2-r$n ] && { say "t2-r$n exists"; exit 1; }; done
[ "$(git -C $W rev-parse --short=13 HEAD)" = a158e50b44e5c ] || { say "$W is not at a158e50b44e5c"; exit 1; }
[ "$(cat /sys/kernel/kexec_crash_loaded)" = 1 ] || { say "kdump not armed"; exit 1; }
[ "$(ss -Htn state established '( sport = :2049 )' | wc -l)" = 0 ] || { say "a client is connected"; exit 1; }
[ "$(modinfo -F srcversion $U/nfsd.ko)" = $NSV ] || { say "updates/'s nfsd is not $NSV"; exit 1; }
st build $W/NFSD_TCP_WRITE_ZEROCOPY/xeu-rig/build-sunrpc.sh $B || { say "build failed"; exit 1; }
grep -q "with another version in the new one: 0; missing from it: 0" $LD/build.out || { say "exports differ: $(tail -1 $LD/build.out)"; exit 1; }
SV=$(modinfo -F srcversion $B/sunrpc/sunrpc.ko); say "built sunrpc $SV"
rm -rf $LD/stack; mkdir -p $LD/stack; cp $B/sunrpc/sunrpc.ko $U/nfsd.ko $LD/stack/; sync
st install env STACK=$LD/stack SUNRPC_KO=none ./swap-sunrpc.sh
st settled ./settled.sh apply
[ "$(cat /sys/module/sunrpc/srcversion)" = $SV ] && [ "$(cat /sys/module/nfsd/srcversion)" = $NSV ] ||
	{ say "running sunrpc $(cat /sys/module/sunrpc/srcversion), nfsd $(cat /sys/module/nfsd/srcversion)"; exit 1; }
say "installed: sunrpc $SV, nfsd $NSV; $(./settled.sh audit rest 2>&1 | tail -1)"
for n in 1400 1401 1402; do ../FLAMEGRAPH/174-kernel-ee747d2/iops.sh $n; done
say "iops-no8f01 all done"
