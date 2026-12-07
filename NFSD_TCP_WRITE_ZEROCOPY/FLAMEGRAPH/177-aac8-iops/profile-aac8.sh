#!/bin/bash
# profile-aac8.sh <pid>: FLAMEGRAPH round 177, the earlier fast profile
# runs done again exactly (Mike, 22 November: "do the exact work the
# earlier 9 out of 9 fast profile runs did!").  Those (t2-r1362 to
# r1381 on the last boot, r1400 to r1402 on this one) ran sunrpc
# AAC8D247BDF5AB573764F3A, and iops-perf.sh's t2-r1415 ran B350 (AE79's
# code with the counts) and wrote perf's data to disk.  So: wait for
# <pid> (iops-perf.sh's last run, t2-r1416) to end, swap in the stack
# kept in $L/updates-546-before-parked-fix (sunrpc AAC8, nfsd FDC9)
# through step.sh, and run round 175's profile-place.sh for t2-r1417
# to r1419 as it is: profile-y.sh, profile-net.sh and profile.sh, with
# its placement and cache counters.  AAC8 is left in updates/.
set -u
X=/home/serviceadmin/snitm/kernel/linux/NFSD_TCP_WRITE_ZEROCOPY/xeu-rig; cd "$X" || exit 1
. ./common.sh > /dev/null 2>&1
P=${1:?profile-aac8.sh <pid>}
LD=/var/tmp/zc-run-logs/profile-aac8-177; mkdir -p $LD
ST=$L/updates-546-before-parked-fix
say() { echo "$(date +%T) $*"; }
while kill -0 $P 2>/dev/null; do sleep 5; done
say "pid $P ended"
for n in 1417 1418 1419; do [ -e $L/t2-r$n ] && { say "t2-r$n exists"; exit 1; }; done
[ "$(ss -Htn state established '( sport = :2049 )' | wc -l)" = 0 ] || { say "a client is connected"; exit 1; }
[ "$(modinfo -F srcversion $ST/sunrpc.ko)" = AAC8D247BDF5AB573764F3A ] || { say "$ST has no AAC8"; exit 1; }
./step.sh $LD install env STACK=$ST SUNRPC_KO=none ./swap-sunrpc.sh
[ "$(cat /sys/module/sunrpc/srcversion)" = AAC8D247BDF5AB573764F3A ] && [ "$(cat /sys/module/nfsd/srcversion)" = FDC929E3275B75DD934AAAC ] ||
	{ say "running sunrpc $(cat /sys/module/sunrpc/srcversion), nfsd $(cat /sys/module/nfsd/srcversion)"; exit 1; }
say "installed: sunrpc AAC8, nfsd FDC9"
../FLAMEGRAPH/175-xfs-ilock/profile-place.sh 1417 3
say "profile-aac8 all done"
