#!/bin/bash
# iops-irq.sh: FLAMEGRAPH round 177, plain IOPS runs with each data
# drive's completion interrupts a second, CPU by CPU (Mike, 22 November:
# "yes, run 3 with the per-drive interrupt counts").  Alone at set
# depths every drive reads in 58 us at 57 in flight (iops-local.sh),
# but over NFS a drive with 60 to 68 in flight shows 138 us: the other
# 80 us are on the server's side of the drive.  Each drive has one
# queue a CPU (nvme<d>q1 to q64), so a read completes on the CPU that
# submitted it.  As iops-disk.sh, for t2-r1426 to r1428 on the running
# sunrpc B350 and nfsd FDC9, nothing built or swapped, the drives in
# their usual order, rtc_stats at the load's fourth, eighth and
# sixteenth seconds and each nvme[0-7]n1's diskstats a second into
# conn/diskstats.txt; and from the load's second second for 24 s, a
# line a second "t <time>" then /proc/interrupts' nvme lines and
# /proc/softirqs into conn/irq.txt: which CPUs take each drive's
# completions, and how many, beside srv-mpstat-w.txt's CPU by CPU.
set -u
X=/home/serviceadmin/snitm/kernel/linux/NFSD_TCP_WRITE_ZEROCOPY/xeu-rig; cd "$X" || exit 1
. ./common.sh > /dev/null 2>&1
SV=B350AFBFD6369962FC33880 NSV=FDC929E3275B75DD934AAAC
RS=/sys/kernel/debug/nfsd/rtc_stats
say() { echo "$(date +%T) $*"; }
for n in 1426 1427 1428; do [ -e $L/t2-r$n ] && { say "t2-r$n exists"; exit 1; }; done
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
irqs() {	# irqs <n>: a line a second of the drives' interrupts and softirqs
	local O=$L/t2-r$1 W=$L/t2-r$1/run/wire-sec.tsv i
	waitsec $W 2 || return; mkdir -p $O/conn
	for i in $(seq 24); do
		echo "t $(date +%s.%N)"; grep -E ' nvme[0-7]q[0-9]+$' /proc/interrupts; cat /proc/softirqs; sleep 1
	done > $O/conn/irq.txt
}
for n in 1426 1427 1428; do
	sampler $n & sp=$!
	disks $n & dp=$!
	irqs $n & ip=$!
	../FLAMEGRAPH/174-kernel-ee747d2/iops.sh $n
	wait $sp $dp $ip
	echo "  diskstats: $(grep -c '^t ' $L/t2-r$n/conn/diskstats.txt 2>/dev/null) seconds"
	echo "  $(grep 'mounted from' $L/t2-r$n/run/geometry.txt | sed 's/ mounted from /@/' | paste -sd' ')"
done
say "after: sunrpc $(cat /sys/module/sunrpc/srcversion), nfsd $(cat /sys/module/nfsd/srcversion); $(./settled.sh audit rest 2>&1 | tail -1)"
say "iops-irq all done"
