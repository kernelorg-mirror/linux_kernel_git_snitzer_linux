#!/usr/bin/python3
# depth.py <seconds> <ms>: FLAMEGRAPH round 195, each data drive's writes
# in flight (/sys/block/nvme{0..7}n1/inflight, the block layer's count)
# every <ms> milliseconds for <seconds>: how often each depth is seen, 0
# to 16 or more, over all eight drives and for each, and the mean.  A
# sample at 0 is a drive idle.
import sys, time
secs, ms = float(sys.argv[1]), float(sys.argv[2]) / 1000
fs = [open('/sys/block/nvme%dn1/inflight' % d) for d in range(8)]
h = [[0] * 17 for _ in range(8)]
n = 0
end = time.monotonic() + secs
nxt = time.monotonic()
while time.monotonic() < end:
    for d, f in enumerate(fs):
        f.seek(0)
        w = int(f.read().split()[1])
        h[d][min(w, 16)] += 1
    n += 1
    nxt += ms
    s = nxt - time.monotonic()
    if s > 0:
        time.sleep(s)
tot = [sum(h[d][k] for d in range(8)) for k in range(17)]
allm = sum(k * tot[k] for k in range(17)) / (8 * n)
print('samples %d a drive at %g ms; all eight: mean %.1f, idle %.2f%%, 1 to 4 %.1f%%, 5 to 8 %.1f%%, 9 to 15 %.1f%%, 16 or more %.1f%%' % (
    n, ms * 1000, allm, 100 * tot[0] / (8 * n), 100 * sum(tot[1:5]) / (8 * n),
    100 * sum(tot[5:9]) / (8 * n), 100 * sum(tot[9:16]) / (8 * n), 100 * tot[16] / (8 * n)))
for d in range(8):
    m = sum(k * h[d][k] for k in range(17)) / n
    print('nvme%dn1 mean %.1f idle %.2f%% depth %s' % (d, m, 100 * h[d][0] / n, ' '.join(str(x) for x in h[d])))
