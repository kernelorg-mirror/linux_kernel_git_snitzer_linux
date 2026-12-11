#!/bin/bash
# cmds.sh <dir> <start-wait-file|-> <delay s>: FLAMEGRAPH round 268, the
# drives' commands per byte.  Waits for <start-wait-file> to have 20 lines
# (a READ pass's wire-sec.tsv: the load at full rate) or <delay> seconds,
# then over 10 s: /proc/diskstats before and after (reads completed and
# sectors read, fields 4 and 6), and every read request issued to a
# drive by size (bpftrace on block:block_rq_issue).  Writes <dir>/ds0,
# ds1, rq.txt and cmds.txt (per data drive: GB/s, commands a second,
# KiB a command, ms busy).
set -u
O=${1:?dir}; W=${2:?file or -}; S=${3:-0}
mkdir -p $O
if [ "$W" != - ]; then
	for i in $(seq 3000); do [ -f $W ] && [ $(wc -l < $W) -ge 20 ] && break; sleep 0.2; done
else
	sleep $S
fi
cat /proc/diskstats > $O/ds0; date +%s.%N > $O/t0
bpftrace -e 'tracepoint:block:block_rq_issue /args.rwbs[0] == 82/ { @n[args.dev >> 20, args.dev & 0xfffff, args.bytes] = count(); } interval:s:10 { exit(); }' > $O/rq.txt 2>&1
cat /proc/diskstats > $O/ds1; date +%s.%N > $O/t1
python3 -I - $O <<'PY'
import sys, re, collections
O = sys.argv[1]
t = float(open(O + '/t1').read()) - float(open(O + '/t0').read())
def ds(f):
    d = {}
    for l in open(f):
        p = l.split()
        if re.fullmatch(r'nvme[0-7]n1', p[2]):
            d[p[2]] = (int(p[3]), int(p[5]), int(p[12]))
    return d
a, b = ds(O + '/ds0'), ds(O + '/ds1')
dev = {}
for k in a:
    mj, mn = open('/sys/block/%s/dev' % k).read().split(':')
    dev[(int(mj), int(mn))] = k
sizes = collections.defaultdict(collections.Counter)
for l in open(O + '/rq.txt'):
    m = re.match(r'@n\[(\d+), (\d+), (\d+)\]: (\d+)', l)
    if m and (int(m[1]), int(m[2])) in dev:
        sizes[dev[(int(m[1]), int(m[2]))]][int(m[3])] += int(m[4])
out = ['window %.1f s' % t, 'drive    GB/s  cmds/s  KiB/cmd  busy%%  sizes issued (KiB: share)'.replace('%%', '%')]
tot = [0, 0]
for k in sorted(a):
    r = b[k][0] - a[k][0]; s = b[k][1] - a[k][1]; busy = b[k][2] - a[k][2]
    tot[0] += r; tot[1] += s
    c = sizes[k]; n = sum(c.values()) or 1
    top = ' '.join('%g:%.0f%%' % (sz / 1024, 100 * v / n) for sz, v in c.most_common(4))
    out.append('%s %6.2f %7.0f %8.1f %6.0f  %s' % (k, s * 512 / t / 1e9, r / t, s * 512 / max(r, 1) / 1024, busy / t / 10, top))
out.append('all      %6.2f %7.0f %8.1f' % (tot[1] * 512 / t / 1e9, tot[0] / t, tot[1] * 512 / max(tot[0], 1) / 1024))
open(O + '/cmds.txt', 'w').write('\n'.join(out) + '\n')
print('\n'.join(out))
PY
