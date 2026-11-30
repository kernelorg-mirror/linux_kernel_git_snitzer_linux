#!/bin/bash
# iops-hist.sh: FLAMEGRAPH round 177, plain IOPS runs with histograms from
# tracepoints of the rtc work items and drain passes (Mike, 22 November:
# "yes, set up the tracepoint histograms and run 3").  On the modules
# iops-placed.sh left (sunrpc 1A357791FEF63CF6DEB13AC with the pool
# counts, nfsd FDC9...), no swap.  Round 174's iops.sh for t2-r1406 to
# r1408; beside each, from the load's fifth second, rtc-hist.bt (three
# windows of 1 s, at about the load's seconds 9, 13 and 17, so a run's
# first seconds are never traced) into $L/t2-r<n>/conn/rtc-hist.txt,
# and as iops-placed.sh the whole of rtc_stats at the load's eighth
# second and 4 s and 8 s on (conn/rtc-t0.txt, -t4, -t8).  No passes:
# nothing in the kernel changes.
set -u
X=/home/serviceadmin/snitm/kernel/linux/NFSD_TCP_WRITE_ZEROCOPY/xeu-rig; cd "$X" || exit 1
. ./common.sh > /dev/null 2>&1
H=../FLAMEGRAPH/177-aac8-iops/rtc-hist.bt
RS=/sys/kernel/debug/nfsd/rtc_stats
say() { echo "$(date +%T) $*"; }
for n in 1406 1407 1408; do [ -e $L/t2-r$n ] && { say "t2-r$n exists"; exit 1; }; done
[ "$(cat /sys/module/sunrpc/srcversion)" = 1A357791FEF63CF6DEB13AC ] || { say "sunrpc $(cat /sys/module/sunrpc/srcversion), not 1A35"; exit 1; }
[ "$(cat /sys/module/nfsd/srcversion)" = FDC929E3275B75DD934AAAC ] || { say "nfsd $(cat /sys/module/nfsd/srcversion), not FDC9"; exit 1; }
A=0x$(awk '$3 == "svc_rtc_work" && $4 == "[sunrpc]" {print $1}' /proc/kallsyms)
B=0x$(awk '$3 == "svc_rtc_work_alt" && $4 == "[sunrpc]" {print $1}' /proc/kallsyms)
[ ${#A} = 18 ] && [ ${#B} = 18 ] || { say "no address for svc_rtc_work ($A) or svc_rtc_work_alt ($B)"; exit 1; }
say "$(./settled.sh audit rest 2>&1 | tail -1); svc_rtc_work $A, svc_rtc_work_alt $B"
wait_sec() {	# wait_sec <n> <s>: until the load's second <s>
	local W=$L/t2-r$1/run/wire-sec.tsv i
	for i in $(seq 3000); do [ -f $W ] && [ $(wc -l < $W) -ge $2 ] && return 0; sleep 0.2; done
	return 1
}
sampler() {
	local O=$L/t2-r$1/conn
	wait_sec $1 8 || return; mkdir -p $O
	cat $RS > $O/rtc-t0.txt; sleep 4; cat $RS > $O/rtc-t4.txt; sleep 4; cat $RS > $O/rtc-t8.txt
}
tracer() {
	local O=$L/t2-r$1/conn
	wait_sec $1 5 || return; mkdir -p $O
	bpftrace --no-warnings $H $A $B > $O/rtc-hist.txt 2>&1
}
for n in 1406 1407 1408; do
	sampler $n & sp=$!
	tracer $n & tp=$!
	../FLAMEGRAPH/174-kernel-ee747d2/iops.sh $n
	wait $sp $tp
	O=$L/t2-r$n/conn
	for t in t0 t4 t8; do
		[ -f $O/rtc-$t.txt ] && echo "  $t: $(grep '^pool_' $O/rtc-$t.txt | paste -sd' ')"
	done
	grep -E "^=== window|^@(wq_runs_all|queued|runs|passes|replies):" $O/rtc-hist.txt | sed 's/^/  /'
done
say "after: $(./settled.sh audit rest 2>&1 | tail -1)"
say "iops-hist all done"
