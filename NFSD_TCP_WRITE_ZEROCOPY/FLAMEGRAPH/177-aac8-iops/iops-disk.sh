#!/bin/bash
# iops-disk.sh: FLAMEGRAPH round 177, plain IOPS runs with each data
# drive's /proc/diskstats a second (Mike, 22 November: "yes, add the
# per-drive diskstats and run 3").  nvme3 and nvme7 have not batched in
# eleven runs, in the fourth place and in the second (iops-swap.sh),
# and nothing read at rest sets them apart.  Here the drives in their
# usual order (nvme3 and nvme7 from .234 again), on the running sunrpc
# B350AFBFD6369962FC33880 and nfsd FDC9, nothing built or swapped.
# Round 174's iops.sh for t2-r1423 to r1425, rtc_stats copied into
# $L/t2-r<n>/conn/ at the load's fourth, eighth and sixteenth seconds
# (rtc-s4, rtc-s8, rtc-s16.txt) and, from the load's second second for
# 24 s, a line a second of each nvme[0-7]n1's diskstats into
# conn/diskstats.txt ("t <time>" then the eight lines): reads completed,
# their time in ms, in flight, busy time, for each drive's latency.
set -u
X=/home/serviceadmin/snitm/kernel/linux/NFSD_TCP_WRITE_ZEROCOPY/xeu-rig; cd "$X" || exit 1
. ./common.sh > /dev/null 2>&1
SV=B350AFBFD6369962FC33880 NSV=FDC929E3275B75DD934AAAC
RS=/sys/kernel/debug/nfsd/rtc_stats
say() { echo "$(date +%T) $*"; }
for n in 1423 1424 1425; do [ -e $L/t2-r$n ] && { say "t2-r$n exists"; exit 1; }; done
[ "$(cat /sys/kernel/kexec_crash_loaded)" = 1 ] || { say "kdump not armed"; exit 1; }
[ "$(ss -Htn state established '( sport = :2049 )' | wc -l)" = 0 ] || { say "a client is connected"; exit 1; }
[ "$(cat /sys/module/sunrpc/srcversion)" = $SV ] && [ "$(cat /sys/module/nfsd/srcversion)" = $NSV ] ||
	{ say "running sunrpc $(cat /sys/module/sunrpc/srcversion), nfsd $(cat /sys/module/nfsd/srcversion)"; exit 1; }
say "sunrpc $SV, nfsd $NSV; $(./settled.sh audit rest 2>&1 | tail -1)"
waitsec() { local W=$1 s=$2 i; for i in $(seq 3000); do [ -f $W ] && [ $(wc -l < $W) -ge $s ] && return 0; sleep 0.2; done; return 1; }
sampler() {	# sampler <n>
	local O=$L/t2-r$1 W=$L/t2-r$1/run/wire-sec.tsv
	waitsec $W 4 || return; mkdir -p $O/conn; cat $RS > $O/conn/rtc-s4.txt
	waitsec $W 8 && cat $RS > $O/conn/rtc-s8.txt
	waitsec $W 16 && cat $RS > $O/conn/rtc-s16.txt
}
disks() {	# disks <n>: a line a second of each data drive's diskstats
	local O=$L/t2-r$1 W=$L/t2-r$1/run/wire-sec.tsv i
	waitsec $W 2 || return; mkdir -p $O/conn
	for i in $(seq 24); do
		echo "t $(date +%s.%N)"; awk '$3 ~ /^nvme[0-7]n1$/' /proc/diskstats; sleep 1
	done > $O/conn/diskstats.txt
}
for n in 1423 1424 1425; do
	sampler $n & sp=$!
	disks $n & dp=$!
	../FLAMEGRAPH/174-kernel-ee747d2/iops.sh $n
	wait $sp $dp
	echo "  diskstats: $(grep -c '^t ' $L/t2-r$n/conn/diskstats.txt 2>/dev/null) seconds"
	echo "  $(grep 'mounted from' $L/t2-r$n/run/geometry.txt | sed 's/ mounted from /@/' | paste -sd' ')"
done
say "after: sunrpc $(cat /sys/module/sunrpc/srcversion), nfsd $(cat /sys/module/nfsd/srcversion); $(./settled.sh audit rest 2>&1 | tail -1)"
say "iops-disk all done"
