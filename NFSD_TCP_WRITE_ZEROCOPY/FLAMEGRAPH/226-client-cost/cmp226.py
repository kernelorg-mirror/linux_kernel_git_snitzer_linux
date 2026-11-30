# cmp226.py <cheap n> <costly n>: FLAMEGRAPH round 226, two runs' client
# profiles side by side: cstages.txt's us a READ by stage (by command
# too), and cleaf-all.txt's leaves that differ most.
import re, sys
L = '/var/tmp/zc-run-logs/t2-r'
a, b = sys.argv[1], sys.argv[2]
def stages(n):
    d = {}
    for l in open(L + n + '/cstages.txt').read().splitlines()[3:]:
        m = re.match(r'(.+?)\s+([\d.]+)\s+([\d.]+)\s+([\d.]+)\s+([\d.]+)\s+([\d.]+)\s+[\d.]+%$', l)
        if m: d[m.group(1)] = [float(x) for x in m.groups()[1:]]
    return d
def leaves(n):
    d = {}
    for l in open(L + n + '/cleaf-all.txt'):
        p = l.split()
        if len(p) >= 4: d[p[3]] = float(p[0])
    return d
sa, sb = stages(a), stages(b)
print('by stage, us a READ (fio / kworker / all): t2-r%s, t2-r%s, difference' % (a, b))
for k in sa:
    x, y = sa[k], sb.get(k, [0] * 5)
    print('%-28s %4.2f/%4.2f/%5.2f  %4.2f/%4.2f/%5.2f  %+5.2f' % (k, x[0], x[1], x[4], y[0], y[1], y[4], y[4] - x[4]))
print('%-28s %21.2f  %16.2f  %+5.2f' % ('all', sum(v[4] for v in sa.values()), sum(v[4] for v in sb.values()),
      sum(v[4] for v in sb.values()) - sum(v[4] for v in sa.values())))
la, lb = leaves(a), leaves(b)
d = sorted(((lb.get(k, 0) - la.get(k, 0), k) for k in set(la) | set(lb)), reverse=True)
print('\nleaves costing more in t2-r%s, us a READ' % b)
for v, k in d[:15]: print('%-44s %6.3f %6.3f %+7.3f' % (k, la.get(k, 0), lb.get(k, 0), v))
print('\nleaves costing less in t2-r%s' % b)
for v, k in d[::-1][:8]: print('%-44s %6.3f %6.3f %+7.3f' % (k, la.get(k, 0), lb.get(k, 0), v))
