#!/bin/bash
# settle-recycle.sh: FLAMEGRAPH round 178, the recycle settled (Mike, 23
# November: "yes, do 2 and 3, and hold it at 1024").  sunrpc 2644
# (264446356DF4491333080BF, $L/sunrpc-178-kunit, built from the tip
# 048bd949275ae: the recycle, its shrinker and its KUnit interface; its
# exports the same as F1BC's but for the four the suite imports) goes
# into updates/ with nfsd FDC9, and settled.sh apply holds the recycle
# at 1024.  Then, each through step.sh: the suite
# (svc_reply_recycle_kunit.ko, built beside it, nine cases on a FIFO of
# its own), the WRITE pass (t2-r1489) and the READ pass (t2-r1490), the
# shrinker (echo 2 > drop_caches, the recycle's counters before and
# after), and one IOPS run at settled-iops.sh (174's iops.sh, t2-r1491).
# 2644 stays in updates/.
set -u
X=/home/serviceadmin/snitm/kernel/linux/NFSD_TCP_WRITE_ZEROCOPY/xeu-rig; cd "$X" || exit 1
. ./common.sh > /dev/null 2>&1
LD=/var/tmp/zc-run-logs/settle-recycle-178; mkdir -p $LD
U=/lib/modules/$(uname -r)/updates; NSV=FDC929E3275B75DD934AAAC
B=$L/sunrpc-178-kunit/sunrpc BSV=264446356DF4491333080BF
P=/sys/module/sunrpc/parameters
st() { ./step.sh $LD "$@"; }
say() { echo "$(date +%T) $*"; }
stats() { cat $P/svc_reply_recycle_stats; }
for n in 1489 1490 1491; do [ -e $L/t2-r$n ] && { say "t2-r$n exists"; exit 1; }; done
[ "$(cat /sys/kernel/kexec_crash_loaded)" = 1 ] || { say "kdump not armed"; exit 1; }
[ "$(ss -Htn state established '( sport = :2049 )' | wc -l)" = 0 ] || { say "a client is connected"; exit 1; }
[ "$(modinfo -F srcversion $B/sunrpc.ko)" = $BSV ] || { say "the built sunrpc is not 2644"; exit 1; }
[ "$(modinfo -F srcversion $U/nfsd.ko)" = $NSV ] || { say "updates/'s nfsd is not $NSV"; exit 1; }
rm -rf $LD/stack; mkdir -p $LD/stack; cp $B/sunrpc.ko $U/nfsd.ko $LD/stack/; sync
st install-$BSV env STACK=$LD/stack SUNRPC_KO=none ./swap-sunrpc.sh
st settled-$BSV ./settled.sh apply
a=$(./settled.sh audit rest 2>&1 | tail -1)
[ "$(cat /sys/module/sunrpc/srcversion)" = $BSV ] && [ "$(cat /sys/module/nfsd/srcversion)" = $NSV ] &&
	echo "$a" | grep -q 'the settled setting' ||
	{ say "running sunrpc $(cat /sys/module/sunrpc/srcversion), nfsd $(cat /sys/module/nfsd/srcversion); $a"; exit 1; }
say "running sunrpc $BSV, nfsd $NSV, svc_reply_recycle $(cat $P/svc_reply_recycle); $a"
st kunit-recycle insmod $B/svc_reply_recycle_kunit.ko
cp /sys/kernel/debug/kunit/sunrpc_reply_recycle/results $LD/kunit-results.txt
dmesg > $LD/dmesg.kunit
st kunit-recycle-unload rmmod svc_reply_recycle_kunit
say "suite: $(grep -E '^# Totals|^# sunrpc_reply_recycle' $LD/kunit-results.txt | tail -1)"
grep -E '^\s*not ok ' $LD/kunit-results.txt | sed 's/^/  /'
say "t2-r1489: WRITE pass; before: $(stats)"
./write-check.sh 1489
say "t2-r1489 after: $(stats)"
say "t2-r1490: READ pass; before: $(stats)"
./read-check.sh 1490
say "t2-r1490 after: $(stats)"
say "shrinker: before: $(stats); free $(awk '/MemFree/ {print $2}' /proc/meminfo) kB"
st drop-slab sh -c 'echo 2 > /proc/sys/vm/drop_caches'
say "shrinker: after: $(stats); free $(awk '/MemFree/ {print $2}' /proc/meminfo) kB"
say "t2-r1491: IOPS; before: $(stats)"
../FLAMEGRAPH/174-kernel-ee747d2/iops.sh 1491
say "t2-r1491 after: $(stats)"
say "after: sunrpc $(cat /sys/module/sunrpc/srcversion), nfsd $(cat /sys/module/nfsd/srcversion), svc_reply_recycle $(cat $P/svc_reply_recycle); $(./settled.sh audit rest 2>&1 | tail -1)"
say "settle-recycle all done"
