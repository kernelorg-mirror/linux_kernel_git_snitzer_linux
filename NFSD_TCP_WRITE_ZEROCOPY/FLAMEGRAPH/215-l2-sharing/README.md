# FLAMEGRAPH round 215: the fast and slow server runs, by L2 and placement

Mike, 29 November: "yes" to the cache-line sharing profile first, then
"run ten more placement-recording runs after these".  Round 214 found
the fast IOPS run (t2-r1922) taking about 20 fewer L2 refills a READ on
nfsd's CPUs than the slow ones, at the same instructions; round 214's
port mix per CPU was inconclusive.

**perf c2c cannot run on tardis2.**  It needs Arm SPE (sampled loads
with their data addresses); this Neoverse N2's kernel and firmware
expose no `arm_spe` PMU (`perf c2c record`: "no PMU supports the memory
events").  So no figure here names a data structure.  In its place,
[l2share215.sh](l2share215.sh):

- **Part A** (t2-r1925 to r1930): settled-iops.sh runs of nfs4k.sh at
  iodepth 96 until a fast run (server CPU a READ at most 11.25 us) and
  a slow one (at least 11.5) are both captured.  From the load's eighth
  second, 8 s of `perf record -e l2d_cache_refill -c 20000 -C 8-55`
  (which code takes nfsd's L2 refills), and the CMN's `hnf_snp_sent`
  and `hnf_snp_fwded`: snoops the home nodes sent, and those a core's
  cache answered with the line, i.e. lines moved between cores.
- **Part B** (t2-r1931 to r1940): ten runs, no sampling: round 214's
  per-CPU counters (`ipc214.sh`'s seven events), the CMN's two, the
  rtc's "placed" lines, and 1 s of [conn.bt](conn.bt) (each connection's
  receive and send CPUs) from the load's eighteenth second.
  [place215.sh](place215.sh) sums the placement.

The client on build 554's own modules, the server on build 553 with its
settled stack (sunrpc 4DC9, nfsd 547A, xeu 4FE2).  The script's L2 top
list printed by name, not by count; the figures below are from
`perf report --sort sym` of each run's `l2.data` sorted by samples.

## Results (29 November, 22:31 to 23:26)

| run | IOPS | server us a READ | client us a READ | nfsd IPC | nfsd L2 refills a READ | nfsd LLC hits a READ | lines from another core a READ | nfsd CPUs on both ports | state |
|---|---|---|---|---|---|---|---|---|---|
| `t2-r1925` | 4.49 M | 11.26 | 9.51 | | 282.1 (sampled) | | 63.8 | | slow |
| `t2-r1926` | 4.39 M | 11.81 | 9.73 | | 311.6 (sampled) | | 63.9 | | slow |
| `t2-r1927` | 4.40 M | 11.78 | 9.71 | | 310.9 (sampled) | | 64.5 | | slow |
| `t2-r1928` | 4.45 M | 11.79 | 9.60 | | 302.8 (sampled) | | 63.3 | | slow |
| `t2-r1929` | 4.45 M | 11.51 | 9.60 | | 292.4 (sampled) | | 64.2 | | slow |
| `t2-r1930` | 4.50 M | **11.09** | 9.60 | | **252.7** (sampled) | | 62.4 | | fast |
| `t2-r1931` | 4.46 M | 11.77 | 9.69 | 1.187 | 302.2 | 458 | 63.6 | 26 | slow |
| `t2-r1932` | 4.45 M | **11.22** | 9.71 | 1.271 | **241.1** | 373 | 62.8 | 28 | fast |
| `t2-r1933` | 4.50 M | 11.38 | 9.39 | 1.196 | 302.5 | 462 | 63.8 | 30 | slow |
| `t2-r1934` | 4.59 M | **11.15** | 9.41 | 1.261 | **258.2** | 399 | 62.6 | 24 | fast |
| `t2-r1935` | 4.41 M | 11.76 | 9.69 | 1.195 | 309.5 | 471 | 63.7 | 28 | slow |
| `t2-r1936` | 4.58 M | **11.04** | 9.43 | 1.293 | **236.9** | 371 | 61.4 | 26 | fast |
| `t2-r1937` | 4.41 M | 11.76 | 9.69 | 1.189 | 305.4 | 462 | 63.9 | 28 | slow |
| `t2-r1938` | 4.56 M | **11.23** | 9.47 | 1.275 | **244.6** | 376 | 62.0 | 18 | fast |
| `t2-r1939` | 4.51 M | 11.64 | 9.47 | 1.197 | 302.3 | 460 | 63.1 | 26 | slow |
| `t2-r1940` | (1.81 M, a 20 s stall) | | | 1.292 | 240.1 | 378 | 61.6 | 28 | fast |

LLC hits are LLC reads less LLC read misses.  The Part A refills are
the sampled ones (samples times 20000), the Part B ones counted; the
two agree (Part A's fast 252.7, Part B's 237 to 258).  The rings take
40 to 42 refills a READ in every run, IPC 1.30 to 1.33.

**Two states.**  Fast runs: nfsd L2 refills 237 to 258 a READ, IPC
1.26 to 1.29, 19,169 to 19,597 cycles a READ, server CPU 11.04 to
11.23 us.  Slow runs: 302 to 312, IPC 1.19 to 1.20, 20,557 to 20,776
cycles, 11.38 to 11.81 us.  Only Part A's sampled t2-r1925 (282.1,
11.26 us) and r1929 (292.4, 11.51) fall between; every counted run is
in one band or the other.  Instructions are 24,590 to 24,850 a
READ in both.  Five fast runs of fifteen (t2-r1940 aside).  IOPS
follow the server's state and the client's own cost, which varies on
its own (9.39 to 9.73 us): t2-r1933 and r1939 reached 4.50 and 4.51 M
in the slow state on a cheap client.

**Not cache-line sharing.**  Lines forwarded from another core's cache
are 61.4 to 64.5 a READ, snoops sent 116.5 to 120.3, in either state:
the extra refills do not come from lines moving between cores.

**From the LLC, not from memory.**  A slow run's nfsd CPUs hit the LLC
about 60 to 100 more times a READ (458 to 471 against 371 to 399) and
miss it slightly less (113 to 116 against 125 to 133): lines a fast
run finds in its own L2, a slow run fetches from the LLC.
Memory-stalled cycles are 30.3 to 31.7% in both.

**Spread over all of nfsd's code.**  Fast t2-r1930 against slow
t2-r1926, by function, refills a READ: `_raw_spin_lock` 5.00 / 6.28,
`_raw_spin_unlock_irq` 2.32 / 3.52, `nfsd_exp_borrow` 3.68 / 4.75,
`__tcp_transmit_skb` 2.96 / 3.97, `ip_finish_output2` 1.17 / 2.17,
`down_read_trylock` 4.24 / 5.20, `__up_read` 3.89 / 4.73,
`nfsd_set_fh_dentry` 4.37 / 5.19, `nfsd_fh_borrow` 13.46 / 14.24: about
one refill more in each of the top functions, none standing out.  The
largest takers in either state are `nfsd_fh_borrow` (13.5 to 14.2),
`xfs_iext_lookup_extent` (6.9 to 7.5) and `_raw_spin_lock` (5.0 to 6.3).

**Not placement.**  nfsd CPUs serving both ports: fast runs 18, 24, 26,
28; slow runs 26, 26, 28, 28, 30.  Connections seen 81 to 91 in both,
and the ring CPUs an nfsd CPU receives from, 1.58 to 1.79 on average,
the same.  Round 214's hint (its fast run mixed ports on 34 CPUs) does
not hold up.

So a run is fast or slow from its start, and the difference is how
much of nfsd's working set each core's L2 keeps.  Placement of the
connections is ruled out; what is left is what a run sets up: the
memory behind each connection's and thread's state (where in the L2's
sets its pages fall, or how much of it there is), allocated anew with
every mount and nfsd start.  Not measured yet.

## t2-r1940: a 20 s stall when conn.bt attached

t2-r1940 read 1.81 M IOPS with two new kernel warnings.  The server's
per-second wire sampler wrote nothing for 20.6 s from the load's
eighteenth second, when `conn.bt` began attaching its kprobes to
`tcp_rcv_established` and `tcp_sendmsg_locked`; every other run with
conn.bt (sixteen in rounds 214 and 215) had no gap over 1.0 s.  The
"warnings" are xeu mailbox timeouts on both ports during it
(`XSL_MSG_EU_TX_RING_STATS_GET failed, error: 110`, 10 s apart).  No
oops, no RCU stall report; both ports pinged afterwards and the audit
after the run found the settled setting.  Its counters, from the
window before the stall, are a fast run's.  Its rate is thrown away, and
conn.bt is not to be attached under load again without Mike's word.

## What comes next

- Find what a run sets up that decides its state: compare a fast and a
  slow run's memory at rest before the load (the rtc's and nfsd's
  per-connection allocations, `slabinfo`, the reply recycle's pages),
  and test whether remounting alone flips it (the same nfsd, a new
  mount) or restarting nfsd alone does.
- Round 216's client comparison (3CA0 on 554) is the READ pass's
  question, not this one.
