#!/bin/bash
# profile-parked.sh <first> [count]: FLAMEGRAPH round 182, the rtc pool's
# parked count (Mike, 24 November: "so to start on the parked count,
# please do a profile run with focus on parked count").  Round 180 found
# its two percpu_counter_add_batch() calls a READ cost 0.06 us, each a
# miss on the CPU's own line of pool->parked.  Each run is round 175's
# profile-place.sh run at settled-iops (cycles over the load's seconds 8
# to 16, the cache counters per CPU, the rtc counters), and beside it,
# over seconds 17 to 22, perf record -a -g sampling L1D refills (every
# 20000), L2 refills (every 5000) and LLC read misses (every 1000), the
# READs counted over the same 5 s (/dev/shm/zc-s182-<n>-miss.data, kept).
# Then parked.awk on both records: the parked count's park and unpark
# adds beside the other per-CPU counters on a READ's path, the pool's
# free-list shard and the connection's lists, in us a READ (cycles) and
# refills and misses a READ; into $L/t2-r<n>/parked-cycles.txt,
# parked-l1d.txt, parked-l2d.txt and parked-llc.txt.  Runs t2-r<first>
# on, <count> of them (2 when not given).
set -u
X=/home/serviceadmin/snitm/kernel/linux/NFSD_TCP_WRITE_ZEROCOPY/xeu-rig; cd "$X" || exit 1
. ./common.sh > /dev/null 2>&1
P=../FLAMEGRAPH/182-parked-count
F=${1:?profile-parked.sh <first> [count]}; C=${2:-2}
say() { echo "$(date +%T) $*"; }
reads() { awk '/^proc3 /{print $9}' /proc/net/rpc/nfsd; }
for n in $(seq $F $((F + C - 1))); do [ -e $L/t2-r$n ] && { say "t2-r$n exists"; exit 1; }; done
[ "$(cat /sys/kernel/kexec_crash_loaded)" = 1 ] || { say "kdump not armed"; exit 1; }
[ "$(ss -Htn state established '( sport = :2049 )' | wc -l)" = 0 ] || { say "a client is connected"; exit 1; }
./settled.sh audit rest 2>&1 | tail -1 | grep -q 'the settled setting' ||
	{ say "not settled: $(./settled.sh audit rest 2>&1 | tail -1)"; exit 1; }
SV=$(cat /sys/module/sunrpc/srcversion) NSV=$(cat /sys/module/nfsd/srcversion)
say "sunrpc $SV, nfsd $NSV, svc_reply_recycle $(cat /sys/module/sunrpc/parameters/svc_reply_recycle)"
EV=l1d_cache_refill/period=20000/,l2d_cache_refill/period=5000/,ll_cache_miss_rd/period=1000/
for n in $(seq $F $((F + C - 1))); do
	O=$L/t2-r$n D=/dev/shm/zc-s182-$n-miss.data
	(
		W=$O/run/wire-sec.tsv
		for i in $(seq 3000); do [ -f $W ] && [ $(wc -l < $W) -ge 17 ] && break; sleep 0.2; done
		[ -f $W ] || exit 0
		perf record -q -N -a -g -e $EV -o $D -- sleep 5 > /dev/null 2>&1 & ppid=$!
		sleep 0.3; r0=$(reads); t0=$(date +%s.%N); sleep 5; r1=$(reads); t1=$(date +%s.%N)
		wait $ppid
		mkdir -p $O; echo "reads $((r1 - r0)) seconds $(echo "$t1 - $t0" | bc)" > $O/miss-window.txt
	) & rec=$!
	say "t2-r$n: profile, parked count"
	RTC_SNAP=1 SUNRPC_SV=$SV NFSD_SV=$NSV ../FLAMEGRAPH/175-xfs-ilock/profile-place.sh $n 1
	wait $rec
	R=$(awk '{print $2}' $O/prof-window.txt)
	perf script --kallsyms=/proc/kallsyms -i /dev/shm/zc-s160-$n.data -F comm,cpu,event,ip,sym 2>/dev/null |
		awk -v reads=$R -v hz=999 -f $P/parked.awk > $O/parked-cycles.txt
	if [ -s $O/miss-window.txt ]; then
		R=$(awk '{print $2}' $O/miss-window.txt)
		perf script --kallsyms=/proc/kallsyms -i $D -F comm,cpu,event,ip,sym 2>/dev/null > /dev/shm/zc-s182-$n-miss.txt
		for e in l1d:l1d_cache_refill:20000 l2d:l2d_cache_refill:5000 llc:ll_cache_miss_rd:1000; do
			IFS=: read t name per <<< "$e"
			awk -v reads=$R -v ev=$name:$per -f $P/parked.awk /dev/shm/zc-s182-$n-miss.txt > $O/parked-$t.txt
		done
		rm -f /dev/shm/zc-s182-$n-miss.txt
	fi
	say "t2-r$n parked count, us a READ: $(awk '/counter svc_rtc_after_process$/ {p=$1} /counter svc_rtc_unpark$/ {u=$1} END {printf "park %.4f unpark %.4f", p, u}' $O/parked-cycles.txt)"
	for t in l2d llc; do
		[ -s $O/parked-$t.txt ] && say "t2-r$n parked count, $t a READ: $(awk '/counter svc_rtc_after_process$/ {p=$1} /counter svc_rtc_unpark$/ {u=$1} END {printf "park %.4f unpark %.4f", p, u}' $O/parked-$t.txt)"
	done
done
./settled.sh apply > /dev/null 2>&1
say "after: $(./settled.sh audit rest 2>&1 | tail -1)"
say "profile-parked all done"
