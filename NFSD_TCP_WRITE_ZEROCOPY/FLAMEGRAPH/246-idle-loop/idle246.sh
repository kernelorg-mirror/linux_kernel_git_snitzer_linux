#!/bin/bash
# idle246.sh <profile run> <counts run>: FLAMEGRAPH round 246, what the
# server's idle loop is under READs (Mike, 2 December: "do both, start
# with the idle loop").  Round 245 found 21.12 k cycles a READ on
# nfsd's CPUs and 10.55 on the rings' in the idle loop, a third of
# nfsd's CPUs' cycles, at the settled setting.  Three steps, nothing
# changed on the host:
#
# 1. cal: at rest, wake246 sleeps D us at a time on CPU 30 (an nfsd CPU,
#    idle at rest) for 3 s at each D, under perf stat (cycles and
#    power:cpu_idle on that CPU): counted cycles a wake against wall
#    time a wake says whether the counter runs in WFI (cycles grow with
#    D at up to 2,000 a us) or a sleep costs a fixed amount (flat).
# 2. prof: prof-read.sh <profile run> with KEEP_DATA=1, then the idle
#    samples split by idle246.awk (part of the idle loop, the frame
#    under do_idle, leaf with offset) into t2-r<n>/idle.txt.
# 3. count: a READ pass with, for 8 s from the load's 25th second,
#    perf stat tracepoint counts on each CPU group (idle entries,
#    switches, wakeups, hard interrupts, IPIs, softirqs, hrtimers) and
#    /proc/interrupts by kind, a READ; then bpftrace's idle periods on
#    nfsd's CPUs (how long each), in a window of its own after.
#
# idle246.sh <p> <c> [cal|prof|count]... (all three by default).
set -u
P=${1:?idle246.sh <profile run> <counts run> [steps]}
C=${2:?idle246.sh <profile run> <counts run> [steps]}
shift 2
STEPS=${*:-cal prof count}
R=$(cd "$(dirname "$0")" && pwd)
X=$R/../../xeu-rig; cd $X || exit 1
. ./common.sh > /dev/null 2>&1
say() { echo "$(date +%T) $*"; }
NFSD_CPUS=8-55 RING_CPUS=0-7,56-63
WAKE=$L/wake246 CALCPU=30
[ -x $WAKE ] || gcc -O2 -Wall -o $WAKE $R/wake246.c || exit 1
reads() { awk '/^proc3 /{print $9}' /proc/net/rpc/nfsd; }

cal() {
	local o=$L/t2-r$P-cal.txt d s
	echo "D_us wakes wall_ns_a_wake cycles_a_wake idle_entries_a_wake instructions_a_wake" > $o
	for d in 2 5 10 20 40 80 160 320 1000 4000; do
		perf stat -x, -C $CALCPU -e cycles,instructions,power:cpu_idle -o $L/cal246.stat -- \
			$WAKE $CALCPU $d 3 > $L/cal246.out
		read w ns < $L/cal246.out
		awk -F, -v d=$d -v w=$w -v ns=$ns '$3 == "cycles" {c = $1} $3 == "instructions" {i = $1}
			$3 == "power:cpu_idle" {e = $1}
			END {printf "%s %d %.0f %.0f %.2f %.0f\n", d, w, ns, c / w, e / 2 / w, i / w}' $L/cal246.stat >> $o
	done
	rm -f $L/cal246.stat $L/cal246.out
	say "cal: $o"; cat $o
}

prof() {
	KEEP_DATA=1 ./prof-read.sh $P "the idle loop" || return 1
	local o=$L/t2-r$P D=/dev/shm/zc-s-$P.data
	perf script --kallsyms=/proc/kallsyms -i $D -F comm,cpu,ip,sym,symoff 2>/dev/null |
		awk -v reads=$(awk '{print $2}' $o/prof-window.txt) -v period=${SPERIOD:-2000000} -v out=$o \
		    -f $R/idle246.awk > $o/idle.txt
	rm -f $D
	for g in nfsd rings; do
		[ -s $o/idle-$g.folded ] && ${FG:-/opt/FlameGraph}/flamegraph.pl \
			--title "t2-r$P server $g CPUs, the idle loop" $o/idle-$g.folded > $o/idle-$g.svg 2>/dev/null
	done
	say "prof: $o/idle.txt"; sed -n '1,14p' $o/idle.txt
}

# /proc/interrupts deltas, a READ, by kind and CPU group
irqs() {
	awk -v R=$3 'FNR == 1 { next }
	{ k = $1; lab = ""; for (i = 66; i <= NF; i++) lab = lab " " $i
	  kind = lab ~ /nvme/ ? "nvme" : lab ~ /(xeu|enp1)/ ? "NIC" : lab ~ /arch_timer/ ? "timer" : k ~ /^IPI/ ? k lab : "other"
	  for (c = 0; c < 64; c++) { g = (c >= 8 && c <= 55) ? "nfsd" : "rings"
		if (FILENAME == ARGV[1]) b[k, c] = $(c + 2); else { v[kind, g] += $(c + 2) - b[k, c]; ks[kind] = 1 } } }
	END { for (k in ks) if (v[k, "nfsd"] + v[k, "rings"] > 0)
		printf "%-45s nfsd %8.3f  rings %8.3f\n", k, v[k, "nfsd"] / R, v[k, "rings"] / R }' $1 $2 | sort -k1,1
}

count() {
	local o=$L/t2-r$C EV=power:cpu_idle,sched:sched_switch,sched:sched_wakeup,irq:irq_handler_entry,ipi:ipi_entry,irq:softirq_entry,timer:hrtimer_expire_entry
	[ -e $o ] && { say "t2-r$C exists"; return 1; }
	mkdir -p $o
	(
		W=$o/run/wire-sec.tsv
		for i in $(seq 3000); do [ -f $W ] && [ $(wc -l < $W) -ge 25 ] && break; sleep 0.2; done
		cat /proc/interrupts > $o/irq0.txt
		perf stat -x, -C $NFSD_CPUS -e $EV -o $o/count-nfsd.txt -- sleep 8 > /dev/null 2>&1 & q1=$!
		perf stat -x, -C $RING_CPUS -e $EV -o $o/count-rings.txt -- sleep 8 > /dev/null 2>&1 & q2=$!
		sleep 0.5; r0=$(reads); t0=$(date +%s.%N); sleep 8; r1=$(reads); t1=$(date +%s.%N)
		wait $q1 $q2
		cat /proc/interrupts > $o/irq1.txt
		echo "reads $((r1 - r0)) seconds $(echo "$t1 - $t0" | bc)" > $o/count-window.txt
		# idle periods on nfsd's CPUs, 5 s, after the counts
		r0=$(reads)
		timeout 20 bpftrace -q -e 'tracepoint:power:cpu_idle /cpu >= 8 && cpu <= 55/ {
			if (args->state != 4294967295) { @s[cpu] = nsecs; }
			else if (@s[cpu]) { $d = (nsecs - @s[cpu]) / 1000; @us = hist($d); @n = count(); @tot = sum($d); delete(@s[cpu]); } }
			interval:s:5 { exit(); }' > $o/idle-periods.txt 2>&1
		echo "reads in the bpftrace window $(( $(reads) - r0 ))" >> $o/idle-periods.txt
	) & sp=$!
	RUNTIME=${RUNTIME:-55} ./read-check.sh $C > $o.log 2>&1
	wait $sp
	local rr=$(awk '{print $2}' $o/count-window.txt)
	{
		echo "READs in the window $rr; events a READ, nfsd CPUs and rings (power:cpu_idle is entries and exits)"
		paste -d, $o/count-nfsd.txt $o/count-rings.txt | awk -F, -v R=$rr '$3 ~ /:/ {printf "%-28s nfsd %8.3f  rings %8.3f\n", $3, $1 / R, $(NF > 8 ? 1 + NF / 2 : 1) / R}'
		echo; echo "/proc/interrupts a READ"
		irqs $o/irq0.txt $o/irq1.txt $rr
	} > $o/counts.txt
	say "t2-r$C: $(grep 'read check' $o.log | tail -1 | sed 's/.*read check: //')"
	cat $o/counts.txt; tail -4 $o/idle-periods.txt
}

for s in $STEPS; do $s; done
say "idle246 all done"
