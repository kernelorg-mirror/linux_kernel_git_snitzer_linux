#!/bin/bash
# segs.sh <dir> <wire-sec.tsv>: FLAMEGRAPH round 268.  Once the READ
# pass's wire-sec.tsv has 20 lines (full rate), counts for 10 s every
# request started (kprobe blk_mq_start_request: nvme_queue_rq() and the
# batched nvme_queue_rqs() both start each one) by drive, physical
# segments and bytes, and summarises the data drives' read-sized
# commands: segments a command (a 256 KiB command on 16 KiB pages has 1
# when its pages are physically adjacent, 16 when none are).  Into
# <dir>/segs.txt and segs-summary.txt.  <dir> must not be inside the
# run's own directory, which frame.sh and prof-read.sh want absent.
# Only reads.
set -u
O=${1:?dir}; W=${2:?wire-sec.tsv}
mkdir -p $O
for i in $(seq 6000); do [ -f $W ] && [ $(wc -l < $W) -ge 20 ] && break; sleep 0.2; done
bpftrace -e 'kprobe:blk_mq_start_request { $rq = (struct request *)arg0; if ($rq->q->disk != 0) { @n[str($rq->q->disk->disk_name), $rq->nr_phys_segments, $rq->__data_len >> 10] = count(); } } interval:s:10 { exit(); }' > $O/segs.txt 2>&1
python3 -I - $O <<'PY' | tee $O/segs-summary.txt
import sys, re, collections
O = sys.argv[1]
d = collections.defaultdict(collections.Counter)
for l in open(O + '/segs.txt'):
    m = re.match(r'@n\[(nvme[0-7]n1), (\d+), (\d+)\]: (\d+)', l)
    if m and m[3] == '256':
        d[m[1]][int(m[2])] += int(m[4])
allc = collections.Counter()
for k in sorted(d):
    c = d[k]; n = sum(c.values()); allc.update(c)
    print('%s: %d commands of 256 KiB, segments mean %.2f, %s' % (k, n, sum(s * v for s, v in c.items()) / n,
          ' '.join('%d:%.0f%%' % (s, 100 * v / n) for s, v in sorted(c.items()))))
n = sum(allc.values()) or 1
print('all: %d commands, segments mean %.2f, %s' % (n, sum(s * v for s, v in allc.items()) / n,
      ' '.join('%d:%.1f%%' % (s, 100 * v / n) for s, v in sorted(allc.items()))))
PY
