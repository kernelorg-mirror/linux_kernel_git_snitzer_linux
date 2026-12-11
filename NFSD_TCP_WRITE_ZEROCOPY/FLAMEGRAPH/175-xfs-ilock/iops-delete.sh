#!/bin/bash
# iops-delete.sh <first> [count]: FLAMEGRAPH round 175, IOPS runs that
# delete files, so the fh borrow's hand-off is reached (Mike, 21
# November: "do runs that do trigger delete of files, so that hand-off
# code is exercised.. hopefully the spread is consistent with that
# workload too").  Each is trace-inodegc.sh's run (iops.sh with
# BAL_RM=1: the placement's bal-* files deleted after their load, and
# bpftrace on xfs_inodegc_queue by CPU, task and stack), with
# export_borrow's fh_aged and fh_handed before and after, and where the
# inodegc work was queued: ring CPUs (0-7, 56-63) or nfsd's (8-55).
cd "$(dirname "$0")" || exit 1
N=${1:?iops-delete.sh <first> [count]}; C=${2:-3}
EB=/sys/kernel/debug/nfsd/export_borrow
say() { echo "$(date +%T) $*"; }
fh() { tr ' ' '\n' < $EB | paste - - | awk -v k=$1 '$1 == k {print $2}'; }
for n in $(seq $N $((N + C - 1))); do
	a0=$(fh fh_aged); h0=$(fh fh_handed)
	./trace-inodegc.sh $n
	a1=$(fh fh_aged); h1=$(fh fh_handed)
	T=/var/tmp/zc-run-logs/546/t2-r$n.inodegc.txt
	say "t2-r$n: fh_aged +$((a1 - a0)), fh_handed +$((h1 - h0))"
	awk -F'[][,: ]+' '/^@queue_cpu\[/ {c = $2; v = $NF; if (c < 8 || c > 55) r += v; else s += v}
		END {printf "  inodegc queued: ring CPUs %d, nfsd CPUs %d\n", r, s}' $T
	awk '/^@queue\[/ {split($0, f, ", "); t = f[2]} /^\]: / {sub(/^\]: /, ""); q[t] += $0}
		END {for (t in q) printf "  queued by %s: %d\n", t, q[t]}' $T | sort -t: -k2 -nr | head -4
done
say "iops-delete done"
