#!/bin/bash
# wframe.sh <n>: FLAMEGRAPH round 195, a WRITE pass framed (Mike, 24
# November: "start a round on the WRITE pass getting over 78").  One
# unprofiled write-check.sh, and from the load's 5th second: 5 s of the
# mesh's memory requests and cache fills (x 64 bytes), ten ss samples of
# the server's NFS sockets (Recv-Q: bytes received and not yet read by
# nfsd), every half second each drive's writes in flight
# (/sys/block/*/inflight), and nfsd's threads by state.  Into
# $L/t2-r<n>/: mem.txt, srv-ss.txt, inflight.tsv, nfsd-state.tsv,
# frame.txt.  BT=<file.bt> also runs that trace (this directory's) from
# the load's 5th second for 8 s, with the receive budget's stats before
# and after it, into <file>.txt and budget-stats.txt.  DEPTH=1 also
# samples each drive's writes in flight every 2 ms (depth.py, on CPU 55)
# from the load's 5th second for 8 s, into depth.txt.
set -u
D=$(cd "$(dirname "$0")" && pwd)
X=/home/serviceadmin/snitm/kernel/linux/NFSD_TCP_WRITE_ZEROCOPY/xeu-rig; cd "$X" || exit 1
. ./common.sh > /dev/null 2>&1
n=${1:?wframe.sh <n>}; O=$L/t2-r$n
say() { echo "$(date +%T) $*"; }
[ -e $O ] && { say "t2-r$n exists"; exit 1; }
mkdir -p $O
W=$O/run/wire-sec.tsv
(
	for i in $(seq 3000); do [ -f $W ] && [ $(wc -l < $W) -ge 5 ] && break; sleep 0.2; done
	perf stat -a -x, -e arm_cmn/hnf_mc_reqs/,arm_cmn/hnf_cache_fill/ -o $O/mem.txt -- sleep 5 &
	for i in $(seq 10); do ss -Htmi state established '( sport = :2049 )' >> $O/srv-ss.txt; sleep 0.5; done
	wait
) &
fp=$!
(
	for i in $(seq 3000); do [ -f $W ] && [ $(wc -l < $W) -ge 4 ] && break; sleep 0.2; done
	printf 't\tdev\twrite_inflight\n' > $O/inflight.tsv
	printf 't\tR\tD\tidle\n' > $O/nfsd-state.tsv
	for s in $(seq 24); do
		t=$(date +%s.%N | cut -c1-14)
		for d in 0 1 2 3 4 5 6 7; do read -r r w < /sys/block/nvme${d}n1/inflight; printf '%s\tnvme%s\t%s\n' $t $d $w; done >> $O/inflight.tsv
		ps -L -o stat=,comm= -C nfsd 2>/dev/null | awk -v t=$t '$2 == "nfsd" {s=substr($1,1,1); if (s == "R" || s == "D") c[s]++; else c["o"]++} END {printf "%s\t%d\t%d\t%d\n", t, c["R"], c["D"], c["o"]}' >> $O/nfsd-state.tsv
		sleep 0.5
	done
) &
ip=$!
bp=
if [ -n "${BT:-}" ]; then
	(
		for i in $(seq 3000); do [ -f $W ] && [ $(wc -l < $W) -ge 5 ] && break; sleep 0.2; done
		S=/sys/module/sunrpc/parameters/svc_tcp_rx_budget_stats
		{ echo "before $(date +%s.%N)"; cat $S; } > $O/budget-stats.txt
		bpftrace -e "$(cat $D/$BT) interval:s:8 { exit(); }" > $O/${BT%.bt}.txt 2>&1
		{ echo "after $(date +%s.%N)"; cat $S; } >> $O/budget-stats.txt
	) &
	bp=$!
fi
dp=
if [ "${DEPTH:-0}" = 1 ]; then
	(
		for i in $(seq 3000); do [ -f $W ] && [ $(wc -l < $W) -ge 5 ] && break; sleep 0.2; done
		taskset -c 55 $D/depth.py 8 2 > $O/depth.txt 2>&1
	) &
	dp=$!
fi
./write-check.sh $n
wait $fp; wait $ip; [ -n "$bp" ] && wait $bp; [ -n "$dp" ] && wait $dp
gb=$(grep -m1 '^total' $O/run.log | grep -oE '[0-9.]+')
mem=$(awk -F, '$3 ~ /hnf_mc_reqs/ {printf "%.1f", $1 * 64 / 5e9}' $O/mem.txt)
fill=$(awk -F, '$3 ~ /hnf_cache_fill/ {printf "%.1f", $1 * 64 / 5e9}' $O/mem.txt)
recvq=$(awk '$1 ~ /^[0-9]+$/ && NF >= 4 {t+=$1; k++} END {printf "%.2f", k ? t/k/1e6 : 0}' $O/srv-ss.txt)
infl=$(awk -F'\t' 'NR > 1 {s+=$3; k++; if ($3 == 0) z++} END {printf "%.1f on average, %d%% of samples at 0", k ? s/k : 0, k ? 100*z/k : 0}' $O/inflight.tsv)
st=$(awk -F'\t' 'NR > 1 {r+=$2; d+=$3; s+=$4; k++} END {printf "%.0f running, %.0f in I/O wait, %.0f idle", r/k, d/k, s/k}' $O/nfsd-state.tsv)
echo "t2-r$n: $gb GB/s | memory $mem GB/s, $(awk -v m=$mem -v g=$gb 'BEGIN {printf "%.2f", m / g}') a byte | cache fills $fill | Recv-Q $recvq MB a socket | drives' writes in flight $infl | nfsd threads $st" | tee $O/frame.txt
if [ -n "${BT:-}" ]; then
	grep -E '^pauses' $O/${BT%.bt}.txt
	awk '/^(before|after) / {k++; next} {for (i = 1; i < NF; i += 2) v[k, $i] = $(i + 1)} END {for (f in v) {split(f, a, SUBSEP); if (a[1] == 2) printf "%s +%d\n", a[2], v[2, a[2]] - v[1, a[2]]}}' $O/budget-stats.txt | grep -E '^(admitted|denied|paused|target_paused|target_unkeyed|copies) ' | sort | paste -sd' '
fi
