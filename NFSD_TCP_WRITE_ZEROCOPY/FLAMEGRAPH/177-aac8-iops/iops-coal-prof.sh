#!/bin/bash
# iops-coal-prof.sh: FLAMEGRAPH round 177, IOPS at settled-iops.sh with
# the drives coalescing at 3 completions (d045e3d967cae), plain and
# profiled (Mike, 22 November: "run 3 IOPS runs with settled-iops.sh,
# then run 3 with profiling to see why we cannot consistently get 3.8M
# IOPS").  On the running sunrpc B350 and nfsd FDC9, nothing built or
# swapped.  t2-r1449 to r1451: 174's iops.sh.  t2-r1452 to r1454:
# round 175's profile-place.sh with RTC_SNAP=1 (profile-y.sh,
# profile-net.sh and profile.sh: perf record -a -g from the load's
# eighth second for 8 s, perf stat's cache counters per CPU, placement,
# rtc_stats at the load's fourth, eighth, twelfth and sixteenth
# seconds), the path the earlier fast profile runs took.  Beside every
# run, from the load's second second for 24 s, each data drive's
# diskstats and the drives' interrupts and softirqs a second
# (conn/diskstats.txt, conn/irq.txt), as iops-irq.sh.
set -u
X=/home/serviceadmin/snitm/kernel/linux/NFSD_TCP_WRITE_ZEROCOPY/xeu-rig; cd "$X" || exit 1
. ./common.sh > /dev/null 2>&1
SV=B350AFBFD6369962FC33880 NSV=FDC929E3275B75DD934AAAC
say() { echo "$(date +%T) $*"; }
for n in $(seq 1449 1454); do [ -e $L/t2-r$n ] && { say "t2-r$n exists"; exit 1; }; done
[ "$(cat /sys/kernel/kexec_crash_loaded)" = 1 ] || { say "kdump not armed"; exit 1; }
[ "$(ss -Htn state established '( sport = :2049 )' | wc -l)" = 0 ] || { say "a client is connected"; exit 1; }
[ "$(cat /sys/module/sunrpc/srcversion)" = $SV ] && [ "$(cat /sys/module/nfsd/srcversion)" = $NSV ] ||
	{ say "running sunrpc $(cat /sys/module/sunrpc/srcversion), nfsd $(cat /sys/module/nfsd/srcversion)"; exit 1; }
say "sunrpc $SV, nfsd $NSV; $(./settled.sh audit rest 2>&1 | tail -1)"
waitsec() { local W=$1 s=$2; until [ -f $W ] && [ $(wc -l < $W) -ge $s ]; do sleep 0.2; done; }
samples() {	# samples <n>: diskstats and interrupts a second from the load's second second
	local O=$L/t2-r$1 W=$L/t2-r$1/run/wire-sec.tsv i
	waitsec $W 2; mkdir -p $O/conn
	for i in $(seq 24); do
		echo "t $(date +%s.%N)"; awk '$3 ~ /^nvme[0-7]n1$/' /proc/diskstats
		echo "t $(date +%s.%N)" >&3; grep -E ' nvme[0-7]q[0-9]+$' /proc/interrupts >&3; cat /proc/softirqs >&3
		sleep 1
	done > $O/conn/diskstats.txt 3> $O/conn/irq.txt
}
for n in 1449 1450 1451; do
	samples $n & sp=$!
	../FLAMEGRAPH/174-kernel-ee747d2/iops.sh $n
	wait $sp
done
( for n in 1452 1453 1454; do samples $n; done ) & sp=$!
RTC_SNAP=1 SUNRPC_SV=$SV ../FLAMEGRAPH/175-xfs-ilock/profile-place.sh 1452 3
wait $sp
say "after: sunrpc $(cat /sys/module/sunrpc/srcversion), nfsd $(cat /sys/module/nfsd/srcversion); $(./settled.sh audit rest 2>&1 | tail -1)"
say "iops-coal-prof all done"
