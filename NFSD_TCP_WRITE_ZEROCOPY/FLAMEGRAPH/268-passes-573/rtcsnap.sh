#!/bin/bash
# rtcsnap.sh <run>...: FLAMEGRAPH round 268 (Mike, 11 December: "capture
# rtc_stats during the next READ pass").  For each run, once its
# wire-sec.tsv has 20 lines (the load at full rate, as frame.sh waits):
# /sys/kernel/debug/nfsd/rtc_stats three times 4 s apart, and over the
# same seconds every CPU's busy (mpstat -P ALL 5 1) and the count of NFS
# connections.  Into $L/t2-r<run>/rtcsnap/, with a summary: connections
# a CPU from the "placed" line, connections moved (rebalanced) between
# the first and last sample, and the busy of each CPU in 8-55 against the
# connections it holds.  Only reads.
set -u
L=${L:-/dev/shm/zc-run-logs}
for n in "$@"; do
	O=$L/t2-r$n/rtcsnap; W=$L/t2-r$n/run/wire-sec.tsv
	for i in $(seq 6000); do [ -f $W ] && [ $(wc -l < $W) -ge 20 ] && break; sleep 0.2; done
	[ -f $W ] || { echo "t2-r$n: no wire-sec.tsv"; continue; }
	mkdir -p $O
	mpstat -P ALL 5 1 > $O/mpstat.txt 2>&1 &
	for s in 0 1 2; do
		date +%T.%N > $O/t$s; cat /sys/kernel/debug/nfsd/rtc_stats > $O/rtc_stats.$s
		ss -Htn state established '( sport = :2049 )' | wc -l > $O/conns.$s
		[ $s = 2 ] || sleep 4
	done
	wait
	python3 -I - $O $n <<'PY' | tee $O/summary.txt
import sys, re, collections
O, n = sys.argv[1], sys.argv[2]
def kv(f):
    d = {}
    for l in open(f):
        p = l.split()
        if p and p[0] == 'placed':
            d['placed'] = {int(a): int(b) for a, b in (x.split(':') for x in p[1:])}
        elif len(p) == 2 and p[1].lstrip('-').isdigit():
            d[p[0]] = int(p[1])
    return d
s0, s2 = kv(O + '/rtc_stats.0'), kv(O + '/rtc_stats.2')
pl = s2.get('placed', {})
busy = {}
for l in open(O + '/mpstat.txt'):
    p = l.split()
    if len(p) > 3 and p[0] == 'Average:' and p[1].isdigit():
        busy[int(p[1])] = 100 - float(p[-1])
cpus = range(8, 56)
hist = collections.Counter(pl.get(c, 0) for c in cpus)
print('t2-r%s: %d connections placed on %d CPUs (%s); outside 8-55: %s' % (
    n, sum(pl.values()), len(pl),
    ', '.join('%d CPUs hold %d' % (hist[k], k) for k in sorted(hist)),
    {c: v for c, v in pl.items() if c not in cpus} or 'none'))
print('connections moved by the rebalance in the 8 s: %d (total %d)' % (
    s2.get('rebalanced', 0) - s0.get('rebalanced', 0), s2.get('rebalanced', 0)))
print('NFS connections: %s' % ' '.join(open(O + '/conns.%d' % i).read().strip() for i in range(3)))
by = collections.defaultdict(list)
for c in cpus:
    if c in busy:
        by[pl.get(c, 0)].append(busy[c])
for k in sorted(by):
    v = sorted(by[k])
    print('CPUs holding %d: busy mean %.0f%%, min %.0f%%, max %.0f%%, %d at 95%% or more' % (
        k, sum(v) / len(v), v[0], v[-1], sum(1 for x in v if x >= 95)))
top = sorted(((busy.get(c, 0), c) for c in cpus), reverse=True)[:8]
print('busiest in 8-55: ' + ', '.join('cpu %d %.0f%% (%d conns)' % (c, b, pl.get(c, 0)) for b, c in top))
for g, r in (('rings of a', range(0, 8)), ('rings of b', range(56, 64))):
    v = [busy[c] for c in r if c in busy]
    if v:
        print('%s: mean %.0f%%, max %.0f%%' % (g, sum(v) / len(v), max(v)))
PY
done
