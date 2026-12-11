#!/bin/bash
# clock231.sh: FLAMEGRAPH round 231, the E1 cores' clock under an IOPS
# run (Mike, 1 December: "yes, measure the E1 cores' clock under an IOPS
# run", after David Flynn reported 5 M to 11 M IOPS from pinning the
# CPU clocks).  The server shows Linux no cpufreq or cpuidle driver, so
# the clock is read from the PMU: the cycle counter stops in WFI (an
# idle core counts about 36 k cycles a second), so cycles over busy time
# is the clock while busy.
#  1. at rest: a 3 s busy loop on CPUs 0 16 32 48 63, perf's cycles over
#     task-clock;
#  2. one IOPS run at settled-iops.sh (nfs4k.sh, iodepth 96); in the
#     same 10 s window as its server mpstat (from the load's 8th second
#     on), perf stat -a -A cycles (each CPU) and perf stat --per-thread
#     cycles and task-clock on every nfsd thread;
#  3. the busy loops again at rest.
# perf counts only: no kprobe, no tracepoint.
cd /home/serviceadmin/snitm/kernel/linux/NFSD_TCP_WRITE_ZEROCOPY/xeu-rig || exit 1
. ./common.sh > /dev/null 2>&1
G=$L/clock-231; mkdir -p $G
say() { echo "$(date +%T) $*"; }
loops() {	# loops <tag>
	for c in 0 16 32 48 63; do
		perf stat -x, -e cycles,task-clock -- taskset -c $c timeout 3 sh -c 'while :; do :; done' 2> $G/loop-$1-$c.csv
		awk -F, -v c=$c '$3 == "cycles" {cy = $1} $3 == "task-clock" {ms = $1} END {printf "cpu%s %.3f GHz  ", c, cy / ms / 1e6}' $G/loop-$1-$c.csv
	done; echo
}
n=$(ls -d $L/t2-r[0-9]* 2>/dev/null | sed 's/.*t2-r//' | grep -E '^[0-9]+$' | sort -n | tail -1); n=$((n + 1))
[ -e $L/t2-r$n ] && { say "t2-r$n exists"; exit 1; }
say "at rest before: $(loops before)"
./step.sh $G iops-$n ./settled-iops.sh run ../FLAMEGRAPH/108-4k-randread/nfs4k.sh $n:96 > $G/t2-r$n.log 2>&1 &
run=$!
W=$L/t2-r$n/run/wire-sec.tsv
for i in $(seq 1500); do [ -f $W ] && [ $(wc -l < $W) -ge 8 ] && break; sleep 0.2; done
if [ -f $W ]; then
	pids=$(pgrep -x nfsd | paste -sd,)
	perf stat -a -A -x, -e cycles -- sleep 10 2> $G/cpu-cycles.csv &
	perf stat --per-thread -x, -e cycles,task-clock -p $pids -- sleep 10 2> $G/nfsd-cycles.csv
	wait $!
else
	say "the load never started"
fi
wait $run
say "IOPS t2-r$n: $(grep -E "t2-r$n 4k" $G/t2-r$n.log | tail -1)"
cp $G/cpu-cycles.csv $G/nfsd-cycles.csv $L/t2-r$n/ 2>/dev/null
M=$L/t2-r$n/srv-mpstat-w.txt
# each CPU: cycles / (busy share of 10 s), busy = 100 - idle - iowait
awk -F, 'NR == FNR { if ($1 ~ /^CPU[0-9]+$/ && $4 == "cycles") cy[substr($1, 4)] = $2; next }
	$1 == "Average:" && $2 ~ /^[0-9]+$/ { b = 100 - $(NF) - $6; if (b > 5) printf "cpu%s busy %.0f%% %.3f GHz\n", $2, b, cy[$2] / (b / 100 * 10) / 1e9 }' \
	$G/cpu-cycles.csv FS=' ' <(sed 's/  */ /g' $M) > $G/cpu-ghz.txt
say "each CPU busy over 5%: $(awk '{g = $4; n++; s += g; if (!mn || g < mn) mn = g; if (g > mx) mx = g} END {printf "%d CPUs, %.3f to %.3f GHz, mean %.3f", n, mn, mx, s / n}' $G/cpu-ghz.txt)"
say "nfsd threads: $(awk -F, '$4 == "cycles" {cy += $2} $4 == "task-clock" {ms += $2} END {printf "%.3f GHz over %.1f s of running", cy / ms / 1e6, ms / 1000}' $G/nfsd-cycles.csv)"
say "at rest after: $(loops after)"
./settled.sh audit rest 2>&1 | tail -1
say "clock231 all done"
