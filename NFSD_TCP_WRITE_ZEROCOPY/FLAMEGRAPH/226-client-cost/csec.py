# csec.py <csec-raw.txt>: FLAMEGRAPH round 226, the client's cost by
# perf stat -I interval: its start (t0), each second's READ count with
# its time, then perf's CSV; the READs read off at each interval's ends.
# Columns: second, READs (M/s), cycles a READ, us of CPU a READ (48
# CPUs' cycles at the interval's clock: cycles / READs / GHz, the GHz
# from cycles over 48 CPUs' time), IPC, L2 misses a READ, LLC misses a
# READ.
import sys
parts = open(sys.argv[1]).read().split('==\n')
t0 = float(parts[0].split()[0])
S = [tuple(map(float, l.split()[:2])) for l in parts[1].splitlines() if l.strip()]
def rd(t):
    for i in range(1, len(S)):
        if S[i][0] >= t:
            a, b = S[i - 1], S[i]
            return a[1] + (t - a[0]) / (b[0] - a[0]) * (b[1] - a[1])
    return S[-1][1]
iv = {}
for l in parts[2].splitlines():
    p = l.strip().split(',')
    try: iv.setdefault(float(p[0]), {})[p[3]] = float(p[1])
    except (ValueError, IndexError): pass
print('t\treads_M\tcyc\tus\tipc\tl2\tllc')
prev = 0
for t in sorted(iv):
    r = rd(t0 + t) - rd(t0 + prev); d = t - prev; prev = t
    e = iv[t]
    if r <= 0 or 'cycles' not in e: continue
    ghz = e['cycles'] / (48 * d) / 1e9
    print('%.1f\t%.2f\t%.0f\t%.2f\t%.3f\t%.1f\t%.1f' % (t, r / d / 1e6, e['cycles'] / r,
        e['cycles'] / r / ghz / 1e3, e['instructions'] / e['cycles'],
        e.get('l2_rqsts.miss', 0) / r, e.get('longest_lat_cache.miss', 0) / r))
