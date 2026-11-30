#!/bin/bash
# seq.sh: build 550 (the gitlab kernel with the rx_loan copy counters)
# with round 182's stack in updates/ (sunrpc BEBF, nfsd 3B32), its
# third boot (Mike, 24 November: "please run 1 IOPS run, then a WRITE
# and a READ pass, then 2 more IOPS runs").  t2-r1571 IOPS (round 175's
# profile-place.sh at settled-iops, RTC_SNAP=1), r1572 the WRITE pass,
# r1573 the READ pass, r1574 and r1575 IOPS; round 182's parked.awk on
# each IOPS run's cycles record.
set -u
X=/home/serviceadmin/snitm/kernel/linux/NFSD_TCP_WRITE_ZEROCOPY/xeu-rig; cd "$X" || exit 1
. ./common.sh > /dev/null 2>&1
P=../FLAMEGRAPH/182-parked-count
NSV=3B322B07C681FF4DDC51542 BSV=BEBFD8311197657450651EA
# build 550's own xfs: bc8ddcfc26ffc, the ili_lock change, no switch
XSV=8082C5154EB3A88DD14CE37
say() { echo "$(date +%T) $*"; }
for n in $(seq 1571 1575); do [ -e $L/t2-r$n ] && { say "t2-r$n exists"; exit 1; }; done
[ "$(cat /sys/kernel/kexec_crash_loaded)" = 1 ] || { say "kdump not armed"; exit 1; }
[ "$(ss -Htn state established '( sport = :2049 )' | wc -l)" = 0 ] || { say "a client is connected"; exit 1; }
[ "$(cat /sys/module/sunrpc/srcversion)" = $BSV ] && [ "$(cat /sys/module/nfsd/srcversion)" = $NSV ] ||
	{ say "running sunrpc $(cat /sys/module/sunrpc/srcversion), nfsd $(cat /sys/module/nfsd/srcversion)"; exit 1; }
./settled.sh audit rest 2>&1 | tail -1 | grep -q 'the settled setting' ||
	{ say "$(./settled.sh audit rest 2>&1 | tail -1)"; exit 1; }
pk() {	# pk <n>: the parked count and the shard from the run's cycles record
	local O=$L/t2-r$1 R
	R=$(awk '{print $2}' $O/prof-window.txt)
	perf script --kallsyms=/proc/kallsyms -i /dev/shm/zc-s160-$1.data -F comm,cpu,event,ip,sym 2>/dev/null |
		awk -v reads=$R -v hz=999 -f $P/parked.awk > $O/parked-cycles.txt
}
iops() {
	say "t2-r$1: IOPS, sunrpc $BSV"
	RTC_SNAP=1 XFS_SV=$XSV SUNRPC_SV=$BSV NFSD_SV=$NSV ../FLAMEGRAPH/175-xfs-ilock/profile-place.sh $1 1
	pk $1
	say "t2-r$1 $(tail -1 $L/t2-r$1/rw.tsv)"
}
iops 1571
say "t2-r1572: WRITE pass"
./write-check.sh 1572
say "t2-r1573: READ pass"
./read-check.sh 1573
say "t2-r1573 $(grep -E '^drives of|^server CPUs busy' $L/t2-r1573/run/summary.txt 2>/dev/null | tr '\n' ' ')"
iops 1574
iops 1575
say "after: $(./settled.sh audit rest 2>&1 | tail -1)"
say "seq-183 all done"
