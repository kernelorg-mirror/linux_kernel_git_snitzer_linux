#!/bin/bash
# t1152-224.sh: FLAMEGRAPH round 224 (Mike, 30 November: "yes, run three
# IOPS runs at 1152 threads").  Round 223: nfsd's L2 refills a READ sit
# at about 300 while the rtc's rqst pool holds its floor, one rqst an
# nfsd thread (768 at settled-iops.sh), and drop to about 235 each time
# the pool grows (to 1129 and 1156), rising again as it decays back:
# with no spare rqst a CPU takes one freed on another CPU, whose
# svc_rqst is cold in its L2.  The floor is the thread count
# (svc_rtc_pool_size()), so here settled-iops.sh at 1152 nfsd threads
# (EXP_NFSD_THREADS=1152; a test setting, settled-iops.sh unchanged):
# three runs of nfs4k.sh at iodepth 96, as round 213's, and in each,
# from the load's eighth second, 12 s of perf stat -I 1000 on nfsd's
# CPUs (cycles, instructions, l2d_cache_refill) beside each second's
# READs and the pool's size, and the free memory before and after.
cd /home/serviceadmin/snitm/kernel/linux/NFSD_TCP_WRITE_ZEROCOPY/xeu-rig || exit 1
. ./common.sh > /dev/null 2>&1
export EXP_NFSD_THREADS=1152
G=$L/pool-224; mkdir -p $G
say() { echo "$(date +%T) $*"; }
RS=/sys/kernel/debug/nfsd/rtc_stats
n=$(ls -d $L/t2-r[0-9]* 2>/dev/null | sed 's/.*t2-r//' | grep -E '^[0-9]+$' | sort -n | tail -1); N0=$((n + 1))
for i in $(seq $N0 $((N0 + 2))); do [ -e $L/t2-r$i ] && { say "t2-r$i exists"; exit 1; }; done
cpu() { echo "$1" | awk '{ for (i = 1; i <= NF; i++) { if ($i == "IOPS") m = $(i - 2); if ($i == "busy") { k++; if (k == 1) s = $(i + 1); if (k == 2) c = $(i + 1) } } sub("%", "", s); sub("%", "", c); printf "server %.2f us, client %.2f us of CPU a READ", s / 100 * 64 / m, c / 100 * 48 / m }'; }
say "free before: $(awk '/MemFree/ {printf "%.1f GB", $2 / 1e6}' /proc/meminfo)"
for n in $(seq $N0 $((N0 + 2))); do
	O=$L/t2-r$n; mkdir -p $O
	(
		W=$O/run/wire-sec.tsv
		for i in $(seq 1500); do [ -f $W ] && [ $(wc -l < $W) -ge 8 ] && break; sleep 0.2; done
		date +%s.%N > $O/pool-t0.txt
		perf stat -I 1000 -C 8-55 -x, -e cycles,instructions,l2d_cache_refill -o $O/pool-perf.txt -- sleep 12 > /dev/null 2>&1 &
		for s in $(seq 14); do
			echo "$(date +%s.%N) $(awk '/^proc3 /{print $9}' /proc/net/rpc/nfsd) $(awk '$1 == "pool_rqsts" {print $2}' $RS) $(cat /proc/fs/nfsd/threads)"
			sleep 1
		done > $O/pool-sec.txt
		wait
	) & sp=$!
	./step.sh $G iops-$n ./settled-iops.sh run ../FLAMEGRAPH/108-4k-randread/nfs4k.sh $n:96 > $G/t2-r$n.log 2>&1
	wait $sp
	line=$(grep -E "t2-r$n 4k" $G/t2-r$n.log | tail -1)
	l2=$(python3 -I - $O <<'PY'
import sys
O = sys.argv[1]; t0 = float(open(O + '/pool-t0.txt').read())
S = [tuple(map(float, l.split()[:2])) for l in open(O + '/pool-sec.txt')]
def rd(t):
    for i in range(1, len(S)):
        if S[i][0] >= t:
            a, b = S[i - 1], S[i]; return a[1] + (t - a[0]) / (b[0] - a[0]) * (b[1] - a[1])
    return S[-1][1]
iv = {}
for l in open(O + '/pool-perf.txt'):
    p = l.strip().split(',')
    try: iv.setdefault(float(p[0]), {})[p[3]] = float(p[1])
    except (ValueError, IndexError): pass
out = []; prev = 0
for t in sorted(iv):
    r = rd(t0 + t) - rd(t0 + prev); prev = t
    if r > 0: out.append('%d' % (iv[t]['l2d_cache_refill'] / r))
print(' '.join(out))
PY
)
	say "t2-r$n: $(echo "$line" | grep -oE '[0-9.]+ M IOPS') | $(cpu "$line") | nfsd L2 refills a READ by second: $l2 | pool $(awk '{print $3}' $O/pool-sec.txt | sort -n | uniq | paste -sd,) | threads $(awk '{print $4}' $O/pool-sec.txt | sort -u | paste -sd,)"
done
say "free after: $(awk '/MemFree/ {printf "%.1f GB", $2 / 1e6}' /proc/meminfo)"
unset EXP_NFSD_THREADS
./settled.sh audit rest 2>&1 | tail -1
say "t1152-224 all done"
