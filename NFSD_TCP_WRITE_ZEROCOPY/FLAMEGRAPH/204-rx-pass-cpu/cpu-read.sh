#!/bin/bash
# cpu-read.sh <run dir>: iops-cpu.sh's reading of one run.  Work CPUs are
# svc_rtc_cpus (8-55), the rest are the ports' ring CPUs and others.
O=${1:?cpu-read.sh <run dir>}
lo=8; hi=55
awk 'NR == FNR {a[$1] = $2; r[$1] = $3; next} {d += $2 - a[$1]; rt += $3 - r[$1]} END {printf "untraced: %.2f M READs/s, rtt %.0f us\n", d / 10e6, rt * 1000 / d}' <(head -8 $O/cli-ms.txt) <(tail -n +9 $O/cli-ms.txt) 2>/dev/null
awk -v lo=$lo -v hi=$hi '/^Average:/ && $2 ~ /^[0-9]+$/ {c = $2; g = (c >= lo && c <= hi) ? "w" : "o"; b[g] += 100 - $NF; sy[g] += $5; so[g] += $8; k[g]++}
	END {printf "untraced mpstat: work CPUs %d-%d busy %.1f%% (sys %.1f, soft %.1f) | other CPUs busy %.1f%% (sys %.1f, soft %.1f)\n", lo, hi, b["w"] / k["w"], sy["w"] / k["w"], so["w"] / k["w"], b["o"] / k["o"], sy["o"] / k["o"], so["o"] / k["o"]}' $O/srv-mpstat-w.txt
# Interrupts and softirqs a second, untraced, by kind and CPU group.
python3 -I - $O $lo $hi <<'PY'
import sys
O, lo, hi = sys.argv[1], int(sys.argv[2]), int(sys.argv[3])
def rd(f, soft):
    rows = {}
    with open(f) as fh:
        cpus = fh.readline().split()
        for l in fh:
            p = l.split()
            if not p: continue
            name = p[0].rstrip(':')
            vals = []
            for x in p[1:1 + len(cpus)]:
                if not x.isdigit(): break
                vals.append(int(x))
            rest = ' '.join(p[1 + len(vals):])
            rows[name] = (vals, rest)
    return cpus, rows
for f, soft in (("irq", False), ("sirq", True)):
    c0, a = rd(f"{O}/{f}-0.txt", soft); c1, b = rd(f"{O}/{f}-1.txt", soft)
    kinds = {}
    for name, (v1, rest) in b.items():
        v0 = a.get(name, ([0] * len(v1), ''))[0]
        if soft:
            k = name
        elif 'nvme' in rest: k = 'nvme'
        elif 'xeu' in rest or 'enp16' in rest: k = 'port'
        else: k = 'other'
        if soft and k not in ('NET_RX', 'NET_TX', 'BLOCK', 'TIMER', 'SCHED', 'RCU'): continue
        s = kinds.setdefault(k, [0, 0, set()])
        for i, (x0, x1) in enumerate(zip(v0, v1)):
            d = x1 - x0
            if d <= 0: continue
            if lo <= i <= hi: s[0] += d; s[2].add(i)
            else: s[1] += d
    print(("softirqs" if soft else "interrupts") + " a second (untraced): " + " | ".join(
        f"{k} work CPUs {v[0] / 10 / 1000:.0f}k on {len(v[2])}, others {v[1] / 10 / 1000:.0f}k" for k, v in sorted(kinds.items())))
PY
# The traced 5 s, per work CPU, then as the mean and range over them.
python3 -I - $O/cpu-pass.txt $lo $hi <<'PY'
import sys, re, collections
f, lo, hi = sys.argv[1], int(sys.argv[2]), int(sys.argv[3])
v = collections.defaultdict(dict); conns = collections.Counter(); same = {}; hist = []
inh = False
for l in open(f):
    m = re.match(r'@(\w+)\[(\d+|true|false)(?:, (\d+))?\]: (\d+)', l)
    if m:
        name, x, val = m.group(1), m.group(3), int(m.group(4))
        if name == 'qcpu_same': same[m.group(2) == 'true'] = val; inh = False; continue
        c = int(m.group(2))
        if name == 'conns': conns[c] += 1
        else: v[name][c] = val
        inh = False; continue
    if l.startswith('@wait_us'): inh = True; continue
    if inh and l.startswith('[') and not re.search(r'\s0 \|', l): hist.append(l.rstrip())
cpus = [c for c in range(lo, hi + 1) if c in v.get('passes', {})]
T = 5e9
def rng(xs): return f"{sum(xs) / len(xs):.1f} ({min(xs):.1f} to {max(xs):.1f})" if xs else "-"
print(f"traced: {len(cpus)} work CPUs ran passes, {rng([conns[c] for c in cpus])} connections a CPU, other CPUs ran {sum(1 for c in v.get('passes', {}) if not lo <= c <= hi)}")
print(f"traced: passes a CPU {rng([v['passes'][c] / 5 / 1000 for c in cpus])} k/s, wait from queueing {rng([v['wait'].get(c, 0) / 1000 for c in cpus])} us, queued from the work CPU itself {100 * same.get(True, 0) / max(1, sum(same.values())):.0f}%")
parts = [('pass', 'pass'), ('in it: completions', 'resume'), ('receive step', 'recv'), ('calls processed', 'fast'), ('sends', 'send'), ('NET_RX softirq', 'netrx'), ('BLOCK softirq', 'block'), ('hard IRQs', 'hardirq')]
print("traced, % of each work CPU: " + " | ".join(f"{t} {rng([100 * v[k].get(c, 0) / T for c in cpus])}" for t, k in parts))
print(f"traced: a pass {rng([v['pass'][c] / v['passes'][c] / 1000 for c in cpus])} us, calls taken a pass {rng([v['fasts'].get(c, 0) / v['passes'][c] for c in cpus])}, replies a pass {rng([v['resumes'].get(c, 0) / v['passes'][c] for c in cpus])}")
print("traced: wait from queueing, us: " + "  ".join(re.sub(r'\s+', ' ', h).split(' |')[0].replace('[', '').replace(')', '') for h in hist))
PY
