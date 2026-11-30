#!/bin/bash
# iops-perf.sh: FLAMEGRAPH round 177, IOPS runs with perf on the server
# and the drain passes counted per connection (Mike, 22 November: "yes,
# run 3 with perf on the server"), to see whether the runs perf makes
# fast are the runs with every mount batching.  On the running sunrpc,
# B350AFBFD6369962FC33880 (bf7f6b82e238d's per-connection counts), and
# nfsd FDC929E3275B75DD934AAAC, nothing built or swapped.  Each run is
# round 174's iops.sh for t2-r1415 to r1417 with, from the load's
# eighth second for 8 s, the perf of profile.sh and profile-place.sh
# together: perf record -a -g on cycles at 999 Hz (prof.data, deleted
# after: only the run's rate and the counts are wanted) and perf stat
# -a -A on profile-place.sh's cache counters (cache-stat.txt).
# rtc_stats is copied into $L/t2-r<n>/conn/ at the load's fourth
# second (rtc-s4.txt, before perf), then 8, 12, 16 and 20 (rtc-s8 to
# rtc-s20.txt): perf runs from s8 to s16.
set -u
X=/home/serviceadmin/snitm/kernel/linux/NFSD_TCP_WRITE_ZEROCOPY/xeu-rig; cd "$X" || exit 1
. ./common.sh > /dev/null 2>&1
SV=B350AFBFD6369962FC33880 NSV=FDC929E3275B75DD934AAAC
RS=/sys/kernel/debug/nfsd/rtc_stats
EV=cycles,instructions,l2d_cache_refill,ll_cache_rd,ll_cache_miss_rd,stall_backend_mem
say() { echo "$(date +%T) $*"; }
for n in 1415 1416 1417; do [ -e $L/t2-r$n ] && { say "t2-r$n exists"; exit 1; }; done
[ "$(cat /sys/kernel/kexec_crash_loaded)" = 1 ] || { say "kdump not armed"; exit 1; }
[ "$(ss -Htn state established '( sport = :2049 )' | wc -l)" = 0 ] || { say "a client is connected"; exit 1; }
[ "$(cat /sys/module/sunrpc/srcversion)" = $SV ] && [ "$(cat /sys/module/nfsd/srcversion)" = $NSV ] ||
	{ say "running sunrpc $(cat /sys/module/sunrpc/srcversion), nfsd $(cat /sys/module/nfsd/srcversion)"; exit 1; }
say "sunrpc $SV, nfsd $NSV; $(./settled.sh audit rest 2>&1 | tail -1)"
sampler() {	# sampler <n>
	local O=$L/t2-r$1 W=$L/t2-r$1/run/wire-sec.tsv i p q
	for i in $(seq 3000); do [ -f $W ] && [ $(wc -l < $W) -ge 4 ] && break; sleep 0.2; done
	[ -f $W ] || return
	mkdir -p $O/conn
	cat $RS > $O/conn/rtc-s4.txt
	for i in $(seq 100); do [ $(wc -l < $W) -ge 8 ] && break; sleep 0.2; done
	cat $RS > $O/conn/rtc-s8.txt
	perf record -q -N -a -g -e cycles -F 999 -o $O/prof.data -- sleep 8 > /dev/null 2>&1 & p=$!
	perf stat -a -A -x, -e $EV -o $O/cache-stat.txt -- sleep 8 > /dev/null 2>&1 & q=$!
	sleep 4; cat $RS > $O/conn/rtc-s12.txt
	wait $p $q; cat $RS > $O/conn/rtc-s16.txt
	sleep 4; cat $RS > $O/conn/rtc-s20.txt
	rm -f $O/prof.data
}
for n in 1415 1416 1417; do
	sampler $n & sp=$!
	../FLAMEGRAPH/174-kernel-ee747d2/iops.sh $n
	wait $sp
	echo "  snapshots: $(ls $L/t2-r$n/conn/ 2>/dev/null | grep -c '^rtc-s')"
done
say "after: sunrpc $(cat /sys/module/sunrpc/srcversion), nfsd $(cat /sys/module/nfsd/srcversion); $(./settled.sh audit rest 2>&1 | tail -1)"
say "iops-perf all done"
