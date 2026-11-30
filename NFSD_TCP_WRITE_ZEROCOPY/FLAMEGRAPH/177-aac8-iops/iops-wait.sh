#!/bin/bash
# iops-wait.sh: FLAMEGRAPH round 177, plain IOPS runs with each drive's
# completions traced (Mike, 22 November: "yes, run 3 with the
# completion wait traced").  A drive at 55 us takes one interrupt a
# read, at 138 us one for six or seven (iops-irq.sh).  As iops-irq.sh,
# for t2-r1429 to r1431 on the running sunrpc B350 and nfsd FDC9,
# nothing built or swapped, with conn/diskstats.txt and conn/irq.txt a
# second; and from the load's fifth second cq-wait.bt into
# conn/cq-wait.txt: three windows of 1 s (about the load's seconds 9,
# 13 and 17), for each drive the completions an interrupt ends, the
# handler's length, a read's age at completion, the oldest and youngest
# of each batch and what each interrupt found running on its CPU; for
# all CPUs the time in each hard interrupt and softirq.
set -u
X=/home/serviceadmin/snitm/kernel/linux/NFSD_TCP_WRITE_ZEROCOPY/xeu-rig; cd "$X" || exit 1
. ./common.sh > /dev/null 2>&1
SV=B350AFBFD6369962FC33880 NSV=FDC929E3275B75DD934AAAC
RS=/sys/kernel/debug/nfsd/rtc_stats
say() { echo "$(date +%T) $*"; }
for n in 1429 1430 1431; do [ -e $L/t2-r$n ] && { say "t2-r$n exists"; exit 1; }; done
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
tracer() {	# tracer <n>: cq-wait.bt from the load's fifth second
	local O=$L/t2-r$1 W=$L/t2-r$1/run/wire-sec.tsv
	waitsec $W 5 || return; mkdir -p $O/conn
	bpftrace --no-warnings ../FLAMEGRAPH/177-aac8-iops/cq-wait.bt > $O/conn/cq-wait.txt 2>&1
}
irqs() {	# irqs <n>: a line a second of the drives' interrupts and softirqs
	local O=$L/t2-r$1 W=$L/t2-r$1/run/wire-sec.tsv i
	waitsec $W 2 || return; mkdir -p $O/conn
	for i in $(seq 24); do
		echo "t $(date +%s.%N)"; grep -E ' nvme[0-7]q[0-9]+$' /proc/interrupts; cat /proc/softirqs; sleep 1
	done > $O/conn/irq.txt
}
for n in 1429 1430 1431; do
	sampler $n & sp=$!
	disks $n & dp=$!
	irqs $n & ip=$!
	tracer $n & tp=$!
	../FLAMEGRAPH/174-kernel-ee747d2/iops.sh $n
	wait $sp $dp $ip $tp
	echo "  cq-wait: $(grep -c "^=== window" $L/t2-r$n/conn/cq-wait.txt 2>/dev/null) windows"
	echo "  diskstats: $(grep -c '^t ' $L/t2-r$n/conn/diskstats.txt 2>/dev/null) seconds"
	echo "  $(grep 'mounted from' $L/t2-r$n/run/geometry.txt | sed 's/ mounted from /@/' | paste -sd' ')"
done
say "after: sunrpc $(cat /sys/module/sunrpc/srcversion), nfsd $(cat /sys/module/nfsd/srcversion); $(./settled.sh audit rest 2>&1 | tail -1)"
say "iops-wait all done"
