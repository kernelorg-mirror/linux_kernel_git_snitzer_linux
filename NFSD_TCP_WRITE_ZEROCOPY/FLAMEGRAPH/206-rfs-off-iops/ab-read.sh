#!/bin/bash
# ab-read.sh <run dir>: ab-rfs.sh's reading of one run, untraced.  Work
# CPUs are svc_rtc_cpus (8-55); the others are the ring CPUs.
O=${1:?ab-read.sh <run dir>}
echo "flow table during the load $(cat $O/rfs-during.txt), server retransmits $(cat $O/retrans.txt)"
python3 -I - $O <<'PY'
import sys, collections
O = sys.argv[1]
A, B, S = {}, {}, collections.defaultdict(lambda: [0, 0])
for l in open(f"{O}/cli-stages.txt"):
    p = l.split()
    if p and p[0] in ('A', 'B'):
        (A if p[0] == 'A' else B)[p[1]] = [int(x) for x in p[2:8]]
    elif p and p[0] == 'S':
        S[p[1]][0] += int(p[2]); S[p[1]][1] += int(p[3])
srv = collections.defaultdict(lambda: [0, 0])
for l in open(f"{O}/srv-ss.txt"):
    p = l.split()
    srv[p[0]][0] += int(p[1]); srv[p[0]][1] += int(p[2])
tot = q = rt = ex = 0; w_in = w_out = c_in = 0; n = 0
for a in A:
    d = [b - x for b, x in zip(B[a], A[a])]
    ops = d[0]
    if ops <= 0: continue
    rate = ops / 10; cb = d[1] / ops; rb = d[2] / ops
    tot += rate; q += d[3] * 1000 / ops; rt += d[4] * 1000 / ops; ex += d[5] * 1000 / ops; n += 1
    w_in += srv[a][0] / 10 / cb / rate * 1e6; w_out += srv[a][1] / 10 / rb / rate * 1e6; c_in += S[a][0] / 10 / rb / rate * 1e6
print(f"untraced: {tot / 1e6:.2f} M READs/s | client queue {q / n:.0f} us, rtt {rt / n:.0f} us, execute {ex / n:.0f} us | waits: server socket in {w_in / n:.0f} us, server socket out {w_out / n:.0f} us, client socket in {c_in / n:.0f} us")
PY
awk '/^Average:/ && $2 ~ /^[0-9]+$/ {c = $2; g = (c >= 8 && c <= 55) ? "w" : "o"; b[g] += 100 - $NF; sy[g] += $5; so[g] += $8; k[g]++}
	END {printf "server mpstat: work CPUs busy %.1f%% (sys %.1f, soft %.1f) | ring CPUs busy %.1f%% (sys %.1f, soft %.1f)\n", b["w"] / k["w"], sy["w"] / k["w"], so["w"] / k["w"], b["o"] / k["o"], sy["o"] / k["o"], so["o"] / k["o"]}' $O/srv-mpstat-w.txt
python3 -I - $O <<'PY'
import sys
O = sys.argv[1]
def rd(f):
    rows = {}
    with open(f) as fh:
        cpus = fh.readline().split()
        for l in fh:
            p = l.split()
            if not p: continue
            v = []
            for x in p[1:1 + len(cpus)]:
                if not x.isdigit(): break
                v.append(int(x))
            rows[p[0].rstrip(':')] = (v, ' '.join(p[1 + len(v):]))
    return rows
out = []
for f, keys in (("sirq", ("NET_RX",)), ("irq", ("IPI0", "IPI1", "IPI2", "IPI3", "IPI4", "IPI5", "IPI6"))):
    a, b = rd(f"{O}/{f}-0.txt"), rd(f"{O}/{f}-1.txt")
    for k in keys:
        if k not in b: continue
        w = o = 0
        for i, (x0, x1) in enumerate(zip(a[k][0], b[k][0])):
            if 8 <= i <= 55: w += x1 - x0
            else: o += x1 - x0
        if w + o > 100000:
            out.append(f"{k}{' (' + b[k][1] + ')' if b[k][1] else ''} work CPUs {w / 10e3:.0f}k/s, ring CPUs {o / 10e3:.0f}k/s")
print("untraced: " + " | ".join(out))
PY
