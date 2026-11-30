# l2sec.py <run dir>: FLAMEGRAPH round 225, nfsd's L2 refills a READ by
# perf stat -I interval (pool-perf.txt, its start in pool-t0.txt), the
# READs read off pool-sec.txt's per-second counts at each interval's
# ends.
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
