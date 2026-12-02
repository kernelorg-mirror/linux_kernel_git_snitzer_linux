#!/bin/bash
# prof-read.sh <n> [title]: one READ pass (read-check.sh at RUNTIME,
# default 55) with both hosts profiled from the load's 25th second for
# 8 s, by stage, leaf and flame graph: the server through round 160's
# stages.awk, the client through round 161's cstages.awk.  Prints its
# result lines and leaves t2-r<n>/stages.txt, cstages.txt, leaf-*.txt,
# *.folded, *.svg and cycles-check.txt.
#
# Counted cycles since FLAMEGRAPH round 245 (Mike, 2 December: "fix the
# profile method to use counted cycles"): perf record -e cycles at a
# fixed period (-c), not a frequency (-F 999), so each sample is the
# same number of cycles and a stage's "us a READ" is its counted cycles
# at the clock: the server's E1 cores run at a fixed 2.0 GHz (round
# 231), the client's at 3.6 (its all-core turbo, rounds 229 and 231).
# At -F a sample's weight followed how busy its CPU was, so arms that
# left the CPUs more or less busy did not compare and every "us a READ"
# was about 1.65 times the counted cycles (round 244).  perf stat counts
# the cycles of each CPU group in the same window, and cycles-check.txt
# sets them beside the profile's (samples times the period), which
# should agree within a few percent.
#
# SPERIOD and CPERIOD override the periods (default 1 ms of cycles at
# each host's clock: about as many samples as -F 999 took); GHZ and
# CGHZ the clocks.  Both perf data files in /dev/shm, not on root.
# KEEP_DATA=1 leaves the server's there, /dev/shm/zc-s-<n>.data, for a
# round to read again (round 246); the round removes it.
set -u
n=${1:?prof-read.sh <run number> [title]}
TITLE=${2:-READ pass}
X=$(cd "$(dirname "$0")" && pwd); cd "$X" || exit 1
. ./common.sh > /dev/null 2>&1
FG=${FG:-/opt/FlameGraph}
F=$X/../FLAMEGRAPH
GHZ=${GHZ:-2.0} CGHZ=${CGHZ:-3.6}
SPERIOD=${SPERIOD:-2000000} CPERIOD=${CPERIOD:-3600000}
NFSD_CPUS=8-55 RING_CPUS=0-7,56-63
say() { echo "$(date +%T) $*"; }
O=$L/t2-r$n D=/dev/shm/zc-s-$n.data CD=/dev/shm/zc-c-$n.data
[ -e $O ] && { say "t2-r$n exists"; exit 1; }
mkdir -p $O
reads() { awk '/^proc3 /{print $9}' /proc/net/rpc/nfsd; }
(
	W=$O/run/wire-sec.tsv
	for i in $(seq 3000); do [ -f $W ] && [ $(wc -l < $W) -ge 25 ] && break; sleep 0.2; done
	$SSHC "perf record -q -N -a -g -e cycles -c $CPERIOD -o $CD -- sleep 8 > /dev/null 2>&1 & p=\$!
		perf stat -x, -a -e cycles -o $CD.stat -- sleep 8 > /dev/null 2>&1 & q=\$!
		r() { awk '/^proc3 /{print \$9}' /proc/net/rpc/nfs; }
		sleep 0.5; r0=\$(r); t0=\$(date +%s.%N); sleep 8; r1=\$(r); t1=\$(date +%s.%N); wait \$p \$q
		echo reads \$((r1 - r0)) seconds \$(echo \"\$t1 - \$t0\" | bc)" > $O/cprof-window.txt 2>&1 &
	cp=$!
	perf record -q -N -a -g -e cycles -c $SPERIOD -o $D -- sleep 8 > /dev/null 2>&1 & pp=$!
	perf stat -x, -C $NFSD_CPUS -e cycles -o $O/stat-nfsd.txt -- sleep 8 > /dev/null 2>&1 & q1=$!
	perf stat -x, -C $RING_CPUS -e cycles -o $O/stat-rings.txt -- sleep 8 > /dev/null 2>&1 & q2=$!
	sleep 0.5; r0=$(reads); t0=$(date +%s.%N); sleep 8; r1=$(reads); t1=$(date +%s.%N)
	wait $pp $q1 $q2 $cp
	echo "reads $((r1 - r0)) seconds $(echo "$t1 - $t0" | bc)" > $O/prof-window.txt
) & sp=$!
RUNTIME=${RUNTIME:-55} ./read-check.sh $n > $O.log 2>&1
wait $sp
R=$(awk '{print $2}' $O/prof-window.txt)
perf report -i $D --stats 2>/dev/null | grep -iE 'LOST|THROTTLE' | sed 's/^ *//' > $O/perf-stats.txt
perf script --kallsyms=/proc/kallsyms -i $D -F comm,cpu,ip,sym 2>/dev/null |
	awk -v reads=$R -v period=$SPERIOD -v ghz=$GHZ -v out=$O -f $F/160-read-cost/stages.awk > $O/stages.txt
[ -n "${KEEP_DATA:-}" ] || rm -f $D
for g in nfsd rings; do
	[ -s $O/$g.folded ] && $FG/flamegraph.pl --title "t2-r$n server $g CPUs, $TITLE" $O/$g.folded > $O/$g.svg 2>/dev/null
done
CR=$(awk '{print $2}' $O/cprof-window.txt)
$SSHC "perf script --no-inline --kallsyms=/proc/kallsyms -i $CD -F comm,cpu,ip,sym,dso 2>/dev/null" |
	awk -v reads=$CR -v period=$CPERIOD -v ghz=$CGHZ -v out=$O -f $F/161-client-cost/cstages.awk > $O/cstages.txt
$SSHC "cat $CD.stat; rm -f $CD $CD.stat" > $O/stat-client.txt
[ -s $O/client.folded ] && $FG/flamegraph.pl --title "t2-r$n client, $TITLE" $O/client.folded > $O/client.svg 2>/dev/null
# The profile's cycles (samples x period, staged and in the idle loop)
# against perf stat's, a READ, and what perf itself lost or throttled.
cyc() { awk -F, '$3 == "cycles" {print $1}' $1; }
awk -v R=$R -v CR=$CR -v sn=$(cyc $O/stat-nfsd.txt) -v sr=$(cyc $O/stat-rings.txt) -v sc=$(cyc $O/stat-client.txt) \
    -v pn="$(sed -n 's/^k cycles a READ: nfsd CPUs \([0-9.]*\), rings \([0-9.]*\),.*not staged: nfsd CPUs \([0-9.]*\), rings \([0-9.]*\)$/\1 \2 \3 \4/p' $O/stages.txt)" \
    -v pc="$(sed -n 's/.*k cycles a READ \([0-9.]*\), in the idle loop, not staged \([0-9.]*\).*/\1 \2/p' $O/cstages.txt)" 'BEGIN {
	split(pn, p, " "); split(pc, c, " ")
	printf "k cycles a READ, profile staged + idle loop = all / perf stat: server nfsd CPUs %.2f + %.2f = %.2f / %.2f, rings %.2f + %.2f = %.2f / %.2f; client %.2f + %.2f = %.2f / %.2f\n",
		p[1], p[3], p[1] + p[3], sn / R / 1e3, p[2], p[4], p[2] + p[4], sr / R / 1e3, c[1], c[2], c[1] + c[2], sc / CR / 1e3 }' > $O/cycles-check.txt
echo "server perf: $(cat $O/perf-stats.txt | tr '\n' ' ')" >> $O/cycles-check.txt
dr=$(grep -h 'drives of' $O/run/drives.txt 2>/dev/null | sed 's/drives of \(.\) .*reading \([0-9.]* to [0-9.]*\).*/\1 \2/' | paste -sd',')
say "t2-r$n: $(grep 'read check' $O.log | tail -1 | sed 's/.*read check: //') | drives $dr"
say "server: $(head -1 $O/stages.txt | sed 's/^READs in the window [0-9]*; //')"
say "client: $(head -1 $O/cstages.txt | sed 's/^READs in the window [0-9]*; //')"
say "$(cat $O/cycles-check.txt)"
