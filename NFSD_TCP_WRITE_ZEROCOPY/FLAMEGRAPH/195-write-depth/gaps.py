#!/usr/bin/python3
# gaps.py <trace.txt> <rig dir>: FLAMEGRAPH round 195.  From perf script's
# text of gaps.sh's events: each data drive's exact commands in flight
# (issue to completion, matched by device and sector), its idle gaps (the
# last command done to the next issue), and for each gap the WRITE whose
# command ended it, followed back by its thread: where it was when the
# drive went empty.
#   wire     its connection had not yet been queued for a thread
#   queued   its connection was queued, no thread had taken it
#   receive  a thread had the connection, svc_process not yet reached
#   decode   svc_process reached, nfsd's WRITE not started
#   nfsd     the WRITE started, its command not yet issued
# The first 5 ms are left out (commands issued before the trace began).
# A command issued again before it completes (requeued) is counted once:
# the first form counted it twice and t2-r1671's depth drifted up.
import sys, re, collections
DEVS = {}	# 259,minor -> nvmeN, from sysfs
import os
for d in range(8):
    try:
        mm = open('/sys/block/nvme%dn1/dev' % d).read().strip().replace(':', ',')
        DEVS[mm] = 'nvme%d' % d
    except OSError:
        pass
ev = []
line = re.compile(r'^\s*(.+?)\s+(\d+)\s+\[(\d+)\]\s+([\d.]+):\s+(\S+):\s*(.*)$')
import gzip
for l in (gzip.open if sys.argv[1].endswith('.gz') else open)(sys.argv[1], 'rt', errors='replace'):
    m = line.match(l)
    if not m:
        continue
    comm, pid, cpu, t, e, rest = m.groups()
    ev.append((float(t), e, int(pid), comm, rest))
ev.sort(key=lambda x: x[0])
t0 = ev[0][0]; tend = ev[-1][0]; tstart = t0 + 0.005
iss = {}				# (dev, sector) -> issue time
infl = collections.Counter()
last_done = {}			# dev -> time it went to 0
gaps = []				# (dev, t_empty, t_next, pid of next issuer, comm)
# per thread, the last of each step
th = collections.defaultdict(dict)	# pid -> {'deq': t, 'qtime': us, 'client': s, 'proc': t, 'xid': x, 'ws': t}
conn_of_dev = collections.defaultdict(collections.Counter)
stepsat = []
busy = collections.Counter()
rq = re.compile(r'^(\d+,\d+)\s+(\S+)\s+(?:\d+\s+)?\(.*?\)\s+(\d+)\s+\+\s+(\d+)')
nissue = 0; reissued = 0
arr = collections.defaultdict(list); pauses = collections.defaultdict(list); npause = 0
enqs = collections.defaultdict(list)
for t, e, pid, comm, rest in ev:
    if e in ('block:block_rq_issue', 'block:block_rq_complete'):
        m = rq.match(rest)
        if not m:
            continue
        dev, rwbs, sec, nr = m.groups()
        if dev not in DEVS or 'W' not in rwbs:
            continue
        k = (dev, sec)
        if e == 'block:block_rq_issue':
            if infl[dev] == 0 and dev in last_done and last_done[dev] >= tstart:
                gaps.append((dev, last_done[dev], t, pid, comm, dict(th.get(pid, {}))))
            if k in iss:	# issued again (requeued): the same command
                reissued += 1
            else:
                infl[dev] += 1
            iss[k] = t; nissue += 1
            if pid in th and 'client' in th[pid]:
                conn_of_dev[dev][th[pid]['client']] += 1
        else:
            if k in iss:
                del iss[k]; infl[dev] -= 1
                if infl[dev] == 0:
                    last_done[dev] = t
    elif e == 'sunrpc:svc_xprt_enqueue':
        m = re.search(r'client=(\S+)', rest)
        if m:
            enqs[m.group(1)].append(t)
    elif e == 'sunrpc:svc_xprt_dequeue':
        m = re.search(r'client=(\S+).*?wakeup-us=(\d+)\s+qtime-us=(\d+)', rest)
        if m:
            th[pid] = {'deq': t, 'client': m.group(1), 'wake': int(m.group(2)), 'qtime': int(m.group(3))}
    elif e == 'sunrpc:svc_process':
        m = re.search(r'xid=(0x[0-9a-f]+).*proc=(\S+)', rest)
        if m and pid in th:
            th[pid]['proc'] = t; th[pid]['xid'] = m.group(1); th[pid]['op'] = m.group(2)
    elif e == 'sunrpc:svcsock_data_ready':
        m = re.search(r'addr=(\S+)', rest)
        if m:
            arr[m.group(1)].append(t)
    elif e.startswith('probe:zc_admit'):
        m = re.search(r'ret=(-?\d+)', rest)
        if m and pid in th and 'client' in th[pid] and (int(m.group(1)) & 0xff) == 0:
            pauses[th[pid]['client']].append(t); npause += 1
    elif e == 'nfsd:nfsd_write_start':
        if pid in th:
            th[pid]['ws'] = t
# the total time each drive was empty, from tstart
span = tend - tstart
print('traced %.3f s (from 5 ms in), %d write commands issued (%d of them issued again, not counted twice), %d gaps' % (span, nissue, reissued, len(gaps)))
tot = collections.Counter(); cnt = collections.Counter(); lens = []
where_t = collections.Counter(); where_n = collections.Counter()
perdev = collections.defaultdict(list)
qwaits = []; recvs = []; nfsds = []
for dev, te, tn, pid, comm, s in gaps:
    g = tn - te; lens.append(g); perdev[DEVS[dev]].append(g)
    if not s or 'deq' not in s:
        w = 'other (%s)' % re.sub(r'[\d/]+$', '', comm)
    else:
        enq = s['deq'] - s['qtime'] / 1e6
        if s.get('ws') and s['ws'] <= tn and s['ws'] >= s['deq']:
            if s['ws'] <= te:
                w = 'nfsd'
            elif s.get('proc', 0) and s['proc'] <= te:
                w = 'decode'
            elif s['deq'] <= te:
                w = 'receive'
            elif enq <= te:
                w = 'queued'
            else:
                w = 'wire'
        else:
            w = 'not a WRITE thread'
    where_t[w] += g; where_n[w] += 1
nd = len(perdev)
print('drives traced %d; empty %.2f%% of the time on average' % (nd, 100 * sum(lens) / (span * max(nd, 1))))
lens.sort()
if lens:
    pc = lambda q: lens[min(len(lens) - 1, int(q * len(lens)))] * 1e6
    print('gap length: median %.0f us, 90th percentile %.0f, 99th %.0f, longest %.0f; gaps over 100 us hold %.0f%% of the idle time' % (
        pc(0.5), pc(0.9), pc(0.99), lens[-1] * 1e6, 100 * sum(x for x in lens if x > 100e-6) / sum(lens)))
for d in sorted(perdev):
    print('  %s: %d gaps, empty %.2f%%' % (d, len(perdev[d]), 100 * sum(perdev[d]) / span))
print('where the WRITE that ended each gap was when the drive went empty (share of the idle time, of the gaps):')
for w in sorted(where_t, key=lambda k: -where_t[k]):
    print('  %-20s %5.1f%% of the idle time, %5.1f%% of the gaps' % (w, 100 * where_t[w] / sum(where_t.values()), 100 * where_n[w] / len(gaps)))
# for each class, how long the ending WRITE took from its enqueue to its issue, broken down
br = collections.defaultdict(lambda: collections.defaultdict(list))
for dev, te, tn, pid, comm, s in gaps:
    if s and 'deq' in s and s.get('ws') and s.get('proc'):
        enq = s['deq'] - s['qtime'] / 1e6
        b = br['all']
        b['queue (enqueue to dequeue)'].append(s['qtime'])
        b['receive (dequeue to svc_process)'].append((s['proc'] - s['deq']) * 1e6)
        b['decode (svc_process to WRITE start)'].append((s['ws'] - s['proc']) * 1e6)
        b['nfsd (WRITE start to command)'].append((tn - s['ws']) * 1e6)
        b['the thread woken (us, sunrpc)'].append(s['wake'])
print('the WRITEs that ended a gap, each step, median and 90th percentile, us:')
for k, v in br['all'].items():
    v.sort(); print('  %-38s %6.0f %6.0f' % (k, v[len(v) // 2], v[int(0.9 * len(v))]))

# The gaps whose WRITE was on the wire, split by what its connection did
# (only with gaps.sh's EXTRA=1: data_ready and the window's pauses).
import bisect
if arr:
    print('data_ready events %d on %d connections; window pauses %d' % (sum(map(len, arr.values())), len(arr), npause))
    split_t = collections.Counter(); split_n = collections.Counter(); after = []; waited = []
    for dev, te, tn, pid, comm, s2 in gaps:
        if not s2 or 'deq' not in s2 or not (s2.get('ws') and s2['ws'] >= s2['deq']):
            continue
        enq = s2['deq'] - s2['qtime'] / 1e6
        if enq <= te:
            continue
        c = s2['client']; g = tn - te
        pz = pauses.get(c, []); i = bisect.bisect_right(pz, te)
        en = enqs.get(c, [])
        paused = i > 0 and (bisect.bisect_right(en, te) == bisect.bisect_right(en, pz[i - 1]))
        a = arr.get(c, []); j = bisect.bisect_right(a, te)
        before = a[j - 1] if j > 0 else None; first = a[j] if j < len(a) else None
        if paused:
            w = 'paused by the window'
        elif first is not None and first <= enq and (before is None or te - before > 50e-6):
            w = 'its data arrived after'; after.append((enq - te) * 1e6)
        else:
            w = 'its data had arrived, not queued'; waited.append((enq - te) * 1e6)
        split_t[w] += g; split_n[w] += 1
    tt = sum(split_t.values()) or 1; tn_ = sum(split_n.values()) or 1
    print('the gaps whose WRITE was on the wire, by its connection when the drive went empty:')
    for w in sorted(split_t, key=lambda k: -split_t[k]):
        print('  %-34s %5.1f%% of their idle time, %5.1f%% of them' % (w, 100 * split_t[w] / tt, 100 * split_n[w] / tn_))
    for nm, v in (('arrived after: the drive empty to the queueing, us', after), ('had arrived: the drive empty to the queueing, us', waited)):
        if v:
            v.sort(); print('  %s: median %.0f, 90th percentile %.0f' % (nm, v[len(v) // 2], v[int(0.9 * len(v))]))
