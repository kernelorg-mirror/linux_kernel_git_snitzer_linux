#!/bin/bash
# sweep-recycle-iops.sh: FLAMEGRAPH round 181, svc_reply_recycle below
# 1024 at 4 KiB IOPS (Mike, 24 November: "see what impact lower settings
# than 1024 have on the 4K IOPS workload, the lowest value that benefit
# the 4K workload, maybe with a little padding added").  At 1024 the
# recycle costs READ passes 1.5 GB/s and more (t2-r1536 to r1539).
# Waits for ab-recycle-read.sh's last line, then round 175's
# profile-place.sh at settled-iops with EXP_REPLY_RECYCLE: t2-r1540
# 1024, r1541 0, r1542 256, r1543 64, r1544 512, r1545 32, r1546 128,
# r1547 0, r1548 1024 (interleaved, 0 and 1024 again last for the
# drift), the recycle's counters after each.  Then settled.sh apply.
# sunrpc 5C3E, nfsd 3B32.
set -u
X=/home/serviceadmin/snitm/kernel/linux/NFSD_TCP_WRITE_ZEROCOPY/xeu-rig; cd "$X" || exit 1
. ./common.sh > /dev/null 2>&1
P=/sys/module/sunrpc/parameters
say() { echo "$(date +%T) $*"; }
until grep -q 'ab-recycle-read all done' $L/ab-recycle-read-181.log; do sleep 10; done
for n in $(seq 1540 1548); do [ -e $L/t2-r$n ] && { say "t2-r$n exists"; exit 1; }; done
[ "$(cat /sys/kernel/kexec_crash_loaded)" = 1 ] || { say "kdump not armed"; exit 1; }
for r in 1540:1024 1541:0 1542:256 1543:64 1544:512 1545:32 1546:128 1547:0 1548:1024; do
	n=${r%%:*} v=${r##*:}
	say "t2-r$n: svc_reply_recycle $v"
	EXP_REPLY_RECYCLE=$v RTC_SNAP=1 SUNRPC_SV=$(cat /sys/module/sunrpc/srcversion) \
		NFSD_SV=$(cat /sys/module/nfsd/srcversion) ../FLAMEGRAPH/175-xfs-ilock/profile-place.sh $n 1
	say "t2-r$n recycle $(cat $P/svc_reply_recycle): $(cat $P/svc_reply_recycle_stats)"
done
./settled.sh apply > /dev/null 2>&1
say "after: svc_reply_recycle $(cat $P/svc_reply_recycle); $(./settled.sh audit rest 2>&1 | tail -1)"
say "sweep-recycle-iops all done"
