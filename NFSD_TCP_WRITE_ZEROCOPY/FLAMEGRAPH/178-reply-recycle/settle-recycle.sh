#!/bin/bash
# settle-recycle.sh: FLAMEGRAPH round 178, the recycle settled (Mike, 23
# November: "yes, do 2 and 3, and hold it at 1024").  sunrpc 2644
# (264446356DF4491333080BF, $L/sunrpc-178-kunit, built from the tip
# 048bd949275ae: the recycle, its shrinker and its KUnit interface; its
# exports the same as F1BC's but for the four the suite imports) goes
# into updates/ with nfsd FDC9, and settled.sh apply holds the recycle
# at 1024.  Then, each through step.sh: the suite
# (svc_reply_recycle_kunit.ko, built beside it, nine cases on a FIFO of
# its own), the WRITE pass (t2-r1493) and the READ pass (t2-r1494), the
# shrinker (echo 2 > drop_caches, the recycle's counters before and
# after), and one IOPS run at settled-iops.sh (174's iops.sh, t2-r1495).
# 2644 stays in updates/.
#
# Its first run stopped in the shrinker step: the suite's insmod ran
# nothing (kunit is loaded disabled; kunit-recycle.sh runs it), the
# passes read 77.78 and 82.36 GB/s (t2-r1493, r1494), and the write to
# drop_caches spun in do_shrink_slab() once the FIFOs were empty, the
# shrinker reporting 0 scanned, until a WRITE pass (t2-r1492, 77.78) put
# pages through them.  Fixed in 3efa5886d23fe; this runs again on sunrpc
# AC4A (AC4AFEBE290C83ACFEC76D6, $L/sunrpc-178-scanfix, built from it):
# the passes t2-r1493 and r1494, the shrinker, the IOPS run t2-r1495.
# The shrinker step stops the script if the write has not returned in
# 120 s.  AC4A stays in updates/.
set -u
X=/home/serviceadmin/snitm/kernel/linux/NFSD_TCP_WRITE_ZEROCOPY/xeu-rig; cd "$X" || exit 1
. ./common.sh > /dev/null 2>&1
LD=/var/tmp/zc-run-logs/settle-recycle-178; mkdir -p $LD
U=/lib/modules/$(uname -r)/updates; NSV=FDC929E3275B75DD934AAAC
B=$L/sunrpc-178-scanfix/sunrpc BSV=AC4AFEBE290C83ACFEC76D6
P=/sys/module/sunrpc/parameters
st() { ./step.sh $LD "$@"; }
say() { echo "$(date +%T) $*"; }
stats() { cat $P/svc_reply_recycle_stats; }
for n in 1493 1494 1495; do [ -e $L/t2-r$n ] && { say "t2-r$n exists"; exit 1; }; done
[ "$(cat /sys/kernel/kexec_crash_loaded)" = 1 ] || { say "kdump not armed"; exit 1; }
[ "$(ss -Htn state established '( sport = :2049 )' | wc -l)" = 0 ] || { say "a client is connected"; exit 1; }
[ "$(modinfo -F srcversion $B/sunrpc.ko)" = $BSV ] || { say "the built sunrpc is not AC4A"; exit 1; }
[ "$(modinfo -F srcversion $U/nfsd.ko)" = $NSV ] || { say "updates/'s nfsd is not $NSV"; exit 1; }
rm -rf $LD/stack; mkdir -p $LD/stack; cp $B/sunrpc.ko $U/nfsd.ko $LD/stack/; sync
st install-$BSV env STACK=$LD/stack SUNRPC_KO=none ./swap-sunrpc.sh
st settled-$BSV ./settled.sh apply
a=$(./settled.sh audit rest 2>&1 | tail -1)
[ "$(cat /sys/module/sunrpc/srcversion)" = $BSV ] && [ "$(cat /sys/module/nfsd/srcversion)" = $NSV ] &&
	echo "$a" | grep -q 'the settled setting' ||
	{ say "running sunrpc $(cat /sys/module/sunrpc/srcversion), nfsd $(cat /sys/module/nfsd/srcversion); $a"; exit 1; }
say "running sunrpc $BSV, nfsd $NSV, svc_reply_recycle $(cat $P/svc_reply_recycle); $a"
say "t2-r1493: WRITE pass; before: $(stats)"
./write-check.sh 1493
say "t2-r1493 after: $(stats)"
say "t2-r1494: READ pass; before: $(stats)"
./read-check.sh 1494
say "t2-r1494 after: $(stats)"
say "shrinker: before: $(stats); free $(awk '/MemFree/ {print $2}' /proc/meminfo) kB"
st drop-slab sh -c 'echo 2 > /proc/sys/vm/drop_caches' & dp=$!
for i in $(seq 120); do kill -0 $dp 2>/dev/null || break; sleep 1; done
kill -0 $dp 2>/dev/null && { say "shrinker: the write to drop_caches has not returned in 120 s; $(stats)"; exit 1; }
say "shrinker: after: $(stats); free $(awk '/MemFree/ {print $2}' /proc/meminfo) kB"
say "t2-r1495: IOPS; before: $(stats)"
../FLAMEGRAPH/174-kernel-ee747d2/iops.sh 1495
say "t2-r1495 after: $(stats)"
say "after: sunrpc $(cat /sys/module/sunrpc/srcversion), nfsd $(cat /sys/module/nfsd/srcversion), svc_reply_recycle $(cat $P/svc_reply_recycle); $(./settled.sh audit rest 2>&1 | tail -1)"
say "settle-recycle all done"
