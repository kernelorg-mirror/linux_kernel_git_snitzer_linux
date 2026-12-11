#!/bin/bash
# frame.sh <n>: FLAMEGRAPH round 186, a READ pass framed as AGENTS.md
# asks ("Every READ figure is framed against fio and iperf3"), with
# round 106's columns: one unprofiled read-check.sh, and from the load's
# 20th second 5 s of the mesh's memory requests and cache fills
# (arm_cmn hnf_mc_reqs, hnf_cache_fill, x 64 bytes), ten ss samples of
# the server's NFS sockets (Send-Q, not sent, below TCP), and every
# second each drive's reads in flight (/sys/block/*/inflight), to see
# how deep the drives' queues run.  Into $L/t2-r<n>/: mem.txt,
# srv-ss.txt, inflight.tsv, frame.txt.
set -u
X=/home/serviceadmin/snitm/kernel/linux/NFSD_TCP_WRITE_ZEROCOPY/xeu-rig; cd "$X" || exit 1
. ./common.sh > /dev/null 2>&1
n=${1:?frame.sh <n>}; O=$L/t2-r$n
say() { echo "$(date +%T) $*"; }
[ -e $O ] && { say "t2-r$n exists"; exit 1; }
mkdir -p $O
(
	W=$O/run/wire-sec.tsv
	for i in $(seq 3000); do [ -f $W ] && [ $(wc -l < $W) -ge 20 ] && break; sleep 0.2; done
	perf stat -a -x, -e arm_cmn/hnf_mc_reqs/,arm_cmn/hnf_cache_fill/ -o $O/mem.txt -- sleep 5 &
	for i in $(seq 10); do ss -Htmni state established '( sport = :2049 )' >> $O/srv-ss.txt; sleep 0.5; done
	wait
) &
fp=$!
(
	W=$O/run/wire-sec.tsv
	for i in $(seq 3000); do [ -f $W ] && break; sleep 0.2; done
	printf 't\tdev\tread_inflight\n' > $O/inflight.tsv
	for s in $(seq 60); do
		t=$(date +%s)
		for d in 0 1 2 3 4 5 6 7; do read -r r w < /sys/block/nvme${d}n1/inflight; printf '%s\tnvme%s\t%s\n' $t $d $r; done >> $O/inflight.tsv
		sleep 1
	done
) &
ip=$!
./read-check.sh $n
wait $fp; kill $ip 2> /dev/null; wait $ip 2> /dev/null
gb=$(grep -m1 '^total' $O/run.log | grep -oE '[0-9.]+')
mem=$(awk -F, '$3 ~ /hnf_mc_reqs/ {printf "%.1f", $1 * 64 / 5e9}' $O/mem.txt)
fill=$(awk -F, '$3 ~ /hnf_cache_fill/ {printf "%.1f", $1 * 64 / 5e9}' $O/mem.txt)
below=$(awk '/skmem/ {match($0,/,t[0-9]+,/); t+=substr($0,RSTART+2,RLENGTH-3); k++} END {printf "%.2f", k ? t/k/1e6 : 0}' $O/srv-ss.txt)
notsent=$(awk '/notsent:/ {match($0,/notsent:[0-9]+/); t+=substr($0,RSTART+8,RLENGTH-8); k++} END {printf "%.2f", k ? t/k/1e6 : 0}' $O/srv-ss.txt)
sendq=$(awk '$1 ~ /^[0-9]+$/ && NF >= 4 {t+=$2; k++} END {printf "%.2f", k ? t/k/1e6 : 0}' $O/srv-ss.txt)
infl=$(awk -F'\t' 'NR > 1 && $3 > 0 {s+=$3; k++} END {printf "%.1f", k ? s/k : 0}' $O/inflight.tsv)
echo "t2-r$n: $gb GB/s | DMA $(awk -v g=$gb 'BEGIN {printf "%.1f", 2 * g}') | memory $mem GB/s, $(awk -v m=$mem -v g=$gb 'BEGIN {printf "%.2f", m / g}') a byte | cache fills $fill | below TCP $below MB, Send-Q $sendq MB, not sent $notsent MB a socket | drives' reads in flight $infl on average (seconds with any)" | tee $O/frame.txt
