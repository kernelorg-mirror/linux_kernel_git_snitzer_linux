#!/bin/bash
# iops-coal36.sh: FLAMEGRAPH round 177, the drives' coalescing at 3
# and 6 in turns at the new settled defaults (Mike, 22 November: "do
# the counters-reverted A/B with profile runs, but after trying
# coalescing at 3 and 6 (A/B, twice each)").  Plain IOPS runs through
# 174's iops.sh: t2-r1469 at 3, r1470 at 6, r1471 at 3, r1472 at 6.
# 3 is settled-iops.sh's default (EXP_NVME_COAL=0x0102, an interrupt at
# 3 completions or 100 us), 6 is EXP_NVME_COAL=0x0105, which
# settled-iops.sh passes to settled.sh and settled.sh sets and audits;
# settled-iops.sh's "run" puts it back to 0 after each run.  Each run
# takes iops-rbdefault.sh's samplers: each drive's diskstats and
# interrupts a second, rtc_stats at the load's fourth and sixteenth
# seconds, and here also each drive's feature 0x08 read at the load's
# fourth second (conn/coal.txt), so a run shows the value it ran at.
# On the running sunrpc F1BC and nfsd FDC9; nothing in the kernel
# changes.
set -u
X=/home/serviceadmin/snitm/kernel/linux/NFSD_TCP_WRITE_ZEROCOPY/xeu-rig; cd "$X" || exit 1
. ./common.sh > /dev/null 2>&1
SV=F1BC30107C68CFF14BCCBAF NSV=FDC929E3275B75DD934AAAC
RS=/sys/kernel/debug/nfsd/rtc_stats
RUNS="1469:0x0102 1470:0x0105 1471:0x0102 1472:0x0105"
say() { echo "$(date +%T) $*"; }
for r in $RUNS; do n=${r%%:*}; [ -e $L/t2-r$n ] && { say "t2-r$n exists"; exit 1; }; done
[ "$(ss -Htn state established '( sport = :2049 )' | wc -l)" = 0 ] || { say "a client is connected"; exit 1; }
[ "$(cat /sys/module/sunrpc/srcversion)" = $SV ] && [ "$(cat /sys/module/nfsd/srcversion)" = $NSV ] ||
	{ say "running sunrpc $(cat /sys/module/sunrpc/srcversion), nfsd $(cat /sys/module/nfsd/srcversion)"; exit 1; }
say "sunrpc $SV, nfsd $NSV; $(./settled.sh audit rest 2>&1 | tail -1)"
coalnow() { local d; for d in 0 1 2 3 4 5 6 7; do
	printf 'nvme%d %s\n' $d "$(nvme get-feature /dev/nvme$d -f 8 2>/dev/null | sed -n 's/.*Current value: *\(0x\)\{0,1\}\([0-9a-fA-F]*\)$/\2/p')"; done; }
waitsec() { local W=$1 s=$2; until [ -f $W ] && [ $(wc -l < $W) -ge $s ]; do sleep 0.2; done; }
samples() {	# samples <n>: diskstats, interrupts, rtc_stats, feature 0x08
	local O=$L/t2-r$1 W=$L/t2-r$1/run/wire-sec.tsv i
	waitsec $W 2; mkdir -p $O/conn
	for i in $(seq 24); do
		[ $i = 3 ] && { cat $RS > $O/conn/rtc-s4.txt; coalnow > $O/conn/coal.txt; }
		[ $i = 15 ] && cat $RS > $O/conn/rtc-s16.txt
		echo "t $(date +%s.%N)"; awk '$3 ~ /^nvme[0-7]n1$/' /proc/diskstats
		echo "t $(date +%s.%N)" >&3; grep -E ' nvme[0-7]q[0-9]+$' /proc/interrupts >&3; cat /proc/softirqs >&3
		sleep 1
	done > $O/conn/diskstats.txt 3> $O/conn/irq.txt
}
hist() { awk '$1=="conn"{n[$4]++} $1=="rebalanced"{r=$2} END{for(c in n) h[n[c]]++; for(k=1;k<=5;k++) printf "%d ", h[k]+0; printf "| rebalanced %s", r}' $1; }
for r in $RUNS; do
	n=${r%%:*} v=${r##*:}
	say "t2-r$n: EXP_NVME_COAL=$v"
	samples $n & sp=$!
	EXP_NVME_COAL=$v ../FLAMEGRAPH/174-kernel-ee747d2/iops.sh $n
	wait $sp
	echo "  feature 0x08 at s4: $(awk '{printf "%s ", $2}' $L/t2-r$n/conn/coal.txt)"
	for t in s4 s16; do echo "  $t: CPUs holding 1..5: $(hist $L/t2-r$n/conn/rtc-$t.txt)"; done
	echo "  at rest after: $(coalnow | awk '{printf "%s ", $2}')"
done
say "after: $(./settled.sh audit rest 2>&1 | tail -1)"
say "iops-coal36 all done"
