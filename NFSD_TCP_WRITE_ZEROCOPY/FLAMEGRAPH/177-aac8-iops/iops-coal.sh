#!/bin/bash
# iops-coal.sh: FLAMEGRAPH round 177, an A/B of the drives' interrupt
# coalescing (Mike, 22 November: "yes, write it and run the A/B").  A
# drive in the 138 us state takes one interrupt for six or seven reads,
# its mount batching, against one a read at 55 us (iops-irq.sh); the
# drives do not coalesce (feature 0x08 is 0), the state comes by itself
# and nvme3 and nvme7 never reach it.  Here the drives are made to
# coalesce: B is NVMe feature 0x08 at 0x0105 on all eight data drives
# (an interrupt at 6 completions, threshold 5 0's based, or at 100 us,
# the smallest time), A is 0, as at rest.  Not saved (the feature is
# changeable, not saveable), set back to 0 after each B run and by a
# trap on any exit, and every drive's value printed before each run.
# Runs as iops-irq.sh's, A B A B A B for t2-r<N0> on (N0 1432, as
# t2-r1431 ran as A before the set failed: nvme-cli 2.16's -v is not
# --value), on the running sunrpc B350 and nfsd FDC9, the drives in
# their usual order,
# rtc_stats at the load's fourth, eighth and sixteenth seconds and
# conn/diskstats.txt and conn/irq.txt a second.  Nothing in the kernel
# changes; a kept setting would need the WRITE and READ passes.
set -u
X=/home/serviceadmin/snitm/kernel/linux/NFSD_TCP_WRITE_ZEROCOPY/xeu-rig; cd "$X" || exit 1
. ./common.sh > /dev/null 2>&1
SV=B350AFBFD6369962FC33880 NSV=FDC929E3275B75DD934AAAC
RS=/sys/kernel/debug/nfsd/rtc_stats
say() { echo "$(date +%T) $*"; }
N0=${N0:-1432}
RUNS=$(seq $N0 $((N0 + 5)))
for n in $RUNS; do [ -e $L/t2-r$n ] && { say "t2-r$n exists"; exit 1; }; done
[ "$(cat /sys/kernel/kexec_crash_loaded)" = 1 ] || { say "kdump not armed"; exit 1; }
[ "$(ss -Htn state established '( sport = :2049 )' | wc -l)" = 0 ] || { say "a client is connected"; exit 1; }
[ "$(cat /sys/module/sunrpc/srcversion)" = $SV ] && [ "$(cat /sys/module/nfsd/srcversion)" = $NSV ] ||
	{ say "running sunrpc $(cat /sys/module/sunrpc/srcversion), nfsd $(cat /sys/module/nfsd/srcversion)"; exit 1; }
COAL_B=${COAL_B:-0x0105}
coal() {	# coal <value>: feature 0x08 on nvme0..7, then read back
	local d v bad=0
	for d in 0 1 2 3 4 5 6 7; do
		nvme set-feature /dev/nvme$d --feature-id=8 --value=$1 > /dev/null 2>&1 || bad=1
		v=$(nvme get-feature /dev/nvme$d -f 8 2>/dev/null | sed -n 's/.*Current value: *\(0x\)\{0,1\}\([0-9a-fA-F]*\)$/\2/p')
		[ -n "$v" ] && [ $((16#$v)) = $(($1)) ] || bad=1
		printf 'nvme%d=%s ' $d "$v"
	done
	echo; return $bad
}
trap 'say "exit: coalescing back to 0: $(coal 0)"' EXIT
c=$(coal 0) || { say "feature 0x08 not 0 at rest: $c"; exit 1; }
say "at rest: feature 0x08 $c"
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
for n in $RUNS; do
	if [ $(( (n - N0) % 2 )) = 1 ]; then ab=B v=$COAL_B; else ab=A v=0; fi
	c=$(coal $v) || { say "t2-r$n: feature 0x08 not set to $v: $c"; exit 1; }
	say "t2-r$n is $ab: feature 0x08 $c"
	sampler $n & sp=$!
	disks $n & dp=$!
	irqs $n & ip=$!
	../FLAMEGRAPH/174-kernel-ee747d2/iops.sh $n
	wait $sp $dp $ip
	echo "  diskstats: $(grep -c '^t ' $L/t2-r$n/conn/diskstats.txt 2>/dev/null) seconds"
	[ $ab = B ] && { c=$(coal 0) || { say "coalescing not back to 0: $c"; exit 1; }; }
	echo "  $(grep 'mounted from' $L/t2-r$n/run/geometry.txt | sed 's/ mounted from /@/' | paste -sd' ')"
done
say "after: sunrpc $(cat /sys/module/sunrpc/srcversion), nfsd $(cat /sys/module/nfsd/srcversion); $(./settled.sh audit rest 2>&1 | tail -1)"
say "iops-coal all done"
