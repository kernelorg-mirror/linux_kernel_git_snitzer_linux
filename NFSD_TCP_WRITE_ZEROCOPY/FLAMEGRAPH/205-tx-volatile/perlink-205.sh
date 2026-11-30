#!/bin/bash
# perlink-205.sh: FLAMEGRAPH round 205 (Mike, 28 November: ways to keep
# the devices' DMA off the home nodes' contention).  t2-r1811 found the
# home nodes of mesh row 4 stalled on their data channel 31% of the
# time, and probes at rest (README) found the eight drives on row 5
# (RN-Is at x = 0, 2, 7, 9) and the two ports on row 0 (x = 7 and 2).
# One framed READ pass on build 552's own sunrpc at the settled setting
# (t2-r1813), with:
#   from the load's 12th second, 20 s: every crosspoint's data flits
#     sent and stalled to the north, south, east and west and to its
#     device ports 0 and 1 (mxp_*_dat_txflit_valid, _stall), by node
#   from its 34th second, 10 s: every home node's memory requests,
#     cache misses, evictions and memory-controller throttling
# to tell which links are full and whether row 4's home nodes do more
# work or are only in the way.
set -u
X=/home/serviceadmin/snitm/kernel/linux/NFSD_TCP_WRITE_ZEROCOPY/xeu-rig; cd "$X" || exit 1
. ./common.sh > /dev/null 2>&1
n=1813 O=$L/t2-r1813
say() { echo "$(date +%T) $*"; }
[ -e $O ] && { say "t2-r$n exists"; exit 1; }
[ "$(ss -Htn state established '( sport = :2049 )' | wc -l)" = 0 ] || { say "a client is connected"; exit 1; }
[ "$(cat /sys/module/sunrpc/srcversion)" = 85CEBC69F9D9B2FC91634A0 ] || { say "sunrpc is not 85CE"; exit 1; }
./settled.sh audit rest 2>&1 | tail -1 | grep -q 'the settled setting' || { say "not settled"; exit 1; }
ME=arm_cmn/dtc_cycles/
for y in 0 1 2 3 4 5; do for x in 0 1 2 3 4 5 6 7 8 9; do
	id=$(printf 0x%x $(( (x << 7) | (y << 3) )))
	for d in n s e w p0 p1; do for k in valid stall; do
		ME=$ME,arm_cmn/mxp_${d}_dat_txflit_$k,bynodeid=1,nodeid=$id/
	done; done
done; done
HE=arm_cmn/dtc_cycles/
for id in $(cat $L/perhnf-205/hnf-ids.txt); do for e in hnf_mc_reqs hnf_cache_miss hnf_slc_eviction hnf_sn_throttle_all; do
	HE=$HE,arm_cmn/$e,bynodeid=1,nodeid=$id/
done; done
at() { for i in $(seq 3000); do [ -f $O/run/wire-sec.tsv ] && [ $(wc -l < $O/run/wire-sec.tsv) -ge $1 ] && return 0; sleep 0.2; done; return 1; }
say "t2-r$n: READ pass, the crosspoints' data links from 12 s, the home nodes' work from 34 s"
( at 12 && perf stat -a -x, -e $ME -o $O/links.txt -- sleep 20 > /dev/null 2>&1
  at 34 && perf stat -a -x, -e $HE -o $O/hnf-work.txt -- sleep 10 > /dev/null 2>&1 ) &
bg=$!
../FLAMEGRAPH/186-read-pass-profile/frame.sh $n > $L/perlink-205-$n.out 2>&1
wait $bg
say "t2-r$n: $(grep 'check:' $L/perlink-205-$n.out | sed 's/.*check: //')"
say "t2-r$n: $(grep ' DMA ' $L/perlink-205-$n.out | sed 's/^t2-r[0-9]*: //')"
say "t2-r$n: $(grep -c nodeid $O/links.txt) link counts, $(grep -c nodeid $O/hnf-work.txt) home-node counts"
say "perlink-205 all done"
