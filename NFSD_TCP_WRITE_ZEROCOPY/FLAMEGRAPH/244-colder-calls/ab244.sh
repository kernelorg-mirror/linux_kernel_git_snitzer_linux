#!/bin/bash
# ab244.sh: FLAMEGRAPH round 244, why the rest of a READ costs more on
# nfsd's CPUs at GSO 256 KiB (Mike, 2 December: "explore why
# block/NVMe/iomap increased").  Round 243: at 256 KiB TCP/IP send fell
# about 7.3 us a READ on nfsd's CPUs, and every other stage there rose
# 8 to 12% (block, NVMe, iomap +0.93; sunrpc +0.68; nfsd READ +0.56;
# XFS +0.37), the scheduler 22% and the workqueue 16%: as if each call
# ran on colder lines, which round 220 found to be what a slow run is.
# The question: do nfsd's threads sleep and wake more at 256 KiB, and
# do their calls take more L2 refills?  On xeu 472A (kmod-xsight Release
# 18, kept in round 243; settled at 256 KiB), READ
# passes at GSO 64 and 256 KiB in turns, two each, each with, from the
# load's 25th second for 8 s on nfsd's CPUs (8-55), round 220's
# perf record -g -e l2d_cache_refill -c 50000 (refills a READ by stage
# and by leaf, through round 160's stages.awk at hz 20) and perf stat's
# context switches, migrations and the scheduler's wakeups.  Then back at the settled setting.
set -u
X=/home/serviceadmin/snitm/kernel/linux/NFSD_TCP_WRITE_ZEROCOPY/xeu-rig; cd "$X" || exit 1
. ./common.sh > /dev/null 2>&1
G=$L/ab-244; mkdir -p $G
say() { echo "$(date +%T) $*"; }
[ "$(cat /sys/kernel/kexec_crash_loaded)" = 1 ] || { say "kdump not armed"; exit 1; }
[ "$(cat /sys/module/xeu/srcversion)" = 472A716266D88909837422C ] || { say "xeu is not 472A"; exit 1; }
next() { n=$(ls -d $L/t2-r[0-9]* 2>/dev/null | sed 's/.*t2-r//' | grep -E '^[0-9]+$' | sort -n | tail -1); n=$((n + 1)); [ -e $L/t2-r$n ] && { say "t2-r$n exists"; exit 1; }; }
arm() {	# arm <gso> <n>
	export EXP_GSO_MAX=$1
	./settled.sh apply > $G/apply-$2.txt 2>&1
	[ "$(ip -d link show ${PDEVS[a]} | grep -oE 'gso_ipv4_max_size [0-9]+' | awk '{print $2}')" = $1 ] || { say "port a is not at GSO $1; stop"; finish; exit 1; }
}
finish() { unset EXP_GSO_MAX; ./settled.sh apply > $G/apply-end.txt 2>&1; say "back: GSO $(ip -d link show ${PDEVS[a]} | grep -oE 'gso_ipv4_max_size [0-9]+'), $(tail -1 $G/apply-end.txt)"; }
reads() { awk '/^proc3 /{print $9}' /proc/net/rpc/nfsd; }
pass() {	# pass <gso>
	local s=$1 O D sp R dr
	next; O=$L/t2-r$n D=/dev/shm/zc-s244-$n.data; arm $s $n; mkdir -p $O
	(
		W=$O/run/wire-sec.tsv
		for i in $(seq 3000); do [ -f $W ] && [ $(wc -l < $W) -ge 25 ] && break; sleep 0.2; done
		perf record -q -g -C 8-55 -e l2d_cache_refill -c 50000 -o $D -- sleep 8 > /dev/null 2>&1 & pp=$!
		perf stat -x, -C 8-55 -e context-switches,cpu-migrations,sched:sched_wakeup,cycles,instructions -o $O/nfsd-stat.txt -- sleep 8 > /dev/null 2>&1 & ps=$!
		sleep 0.5; r0=$(reads); sleep 8; r1=$(reads)
		wait $pp $ps
		echo "reads $((r1 - r0)) seconds 8" > $O/prof-window.txt
	) & sp=$!
	./read-check.sh $n > $G/t2-r$n.log 2>&1
	wait $sp
	R=$(awk '{print $2}' $O/prof-window.txt)
	perf script --kallsyms=/proc/kallsyms -i $D -F comm,cpu,ip,sym 2>/dev/null | awk -v reads=$R -v hz=20 -v out=$O -f ../FLAMEGRAPH/160-read-cost/stages.awk > $O/refills.txt
	rm -f $D
	local st; st=$(awk -F, -v r=$R '$3 ~ /context-switches|cpu-migrations|sched_wakeup|cycles|instructions/ {v[$3] = $1}
		END {printf "a READ: switches %.2f, migrations %.3f, wakeups %.2f, nfsd cycles %.0f, IPC %.3f",
			v["context-switches"] / r, v["cpu-migrations"] / r, v["sched:sched_wakeup"] / r, v["cycles"] / r,
			v["cycles"] ? v["instructions"] / v["cycles"] : 0}' $O/nfsd-stat.txt)
	dr=$(grep -h 'drives of' $O/run/drives.txt 2>/dev/null | sed 's/drives of \(.\) .*reading \([0-9.]* to [0-9.]*\).*/\1 \2/' | paste -sd',')
	say "GSO $s READ t2-r$n: $(grep 'read check' $G/t2-r$n.log | tail -1 | sed 's/.*read check: //') | drives $dr | L2 refills a READ, nfsd's CPUs: $(head -1 $O/refills.txt | sed 's/.*nfsd CPUs \([0-9.]*\).*/\1/') | $st"
}
for s in 65536 262144 65536 262144; do pass $s; done
finish
say "ab244 all done"
