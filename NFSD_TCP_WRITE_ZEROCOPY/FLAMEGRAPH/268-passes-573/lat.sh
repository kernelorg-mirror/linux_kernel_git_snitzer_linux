#!/bin/bash
# lat.sh <dir>: FLAMEGRAPH round 268.  Times each 256 KiB command on the
# data drives nvme0-7, from block_rq_issue (blk_mq_start_request, the
# driver handed it) to block_rq_complete, keyed by device and sector,
# for 10 s once the eight drives together have read above 50 GB/s for 3
# seconds running (whatever drives them: NFS or a local fio).  Into
# <dir>/lat.txt (bpftrace's maps) and lat-summary.txt (each drive's
# commands a second, mean and log2 histogram in us).  <dir> must not be
# inside a run's own directory.  Only reads.
set -u
O=${1:?dir}; mkdir -p $O
rd() { awk '$3 ~ /^nvme[0-7]n1$/ {s += $6} END {print s}' /proc/diskstats; }
ok=0; p=$(rd)
for i in $(seq 900); do sleep 1; c=$(rd)
	if [ $(( (c - p) * 512 )) -gt 50000000000 ]; then ok=$((ok + 1)); else ok=0; fi; p=$c
	[ $ok -ge 3 ] && break
done
[ $ok -ge 3 ] || { echo "the drives never reached 50 GB/s"; exit 1; }
for d in 0 1 2 3 4 5 6 7; do IFS=: read ma mi < /sys/block/nvme${d}n1/dev; echo "$(( (ma << 20) | mi )) nvme${d}n1"; done > $O/devs.txt
bpftrace -e 'tracepoint:block:block_rq_issue /args->nr_sector == 512/ { @s[args->dev, args->sector] = nsecs; }
tracepoint:block:block_rq_complete /args->nr_sector == 512/ { $t = (uint64)@s[args->dev, args->sector];
	if ($t) { $us = ((uint64)nsecs - $t) / 1000; @hist[args->dev] = hist($us); @mean[args->dev] = avg($us); @n[args->dev] = count(); delete(@s[args->dev, args->sector]); } else { @unmatched = count(); } }
interval:s:10 { clear(@s); exit(); }' > $O/lat.txt 2>&1
python3 -I - $O <<'PY' | tee $O/lat-summary.txt
import sys, re
O = sys.argv[1]
dev = dict(l.split() for l in open(O + '/devs.txt'))
n, mean = {}, {}
for l in open(O + '/lat.txt'):
    m = re.match(r'@(n|mean)\[(\d+)\]: (\d+)', l)
    if m and m[2] in dev: (n if m[1] == 'n' else mean)[dev[m[2]]] = int(m[3])
um = re.search(r'@unmatched: (\d+)', open(O + '/lat.txt').read())
tn = sum(n.values()) or 1
for k in sorted(n):
    print('%s: %6d commands a second, %4d us each on average, %5.1f in flight (rate x time)' % (k, n[k] / 10, mean[k], n[k] / 10 * mean[k] / 1e6))
print('all: %d commands a second, %d us on average; unmatched %s' % (tn / 10, sum(n[k] * mean[k] for k in n) / tn, um[1] if um else 0))
PY
