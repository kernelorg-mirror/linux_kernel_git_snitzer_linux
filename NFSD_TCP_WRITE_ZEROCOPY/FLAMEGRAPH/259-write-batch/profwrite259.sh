#!/bin/bash
# profwrite259.sh <n> [title]: FLAMEGRAPH round 259, the WRITE pass
# (write-check.sh <n>, its usual shape) with the client profiled as
# prof-read.sh profiles it for READs: counted cycles (perf record -c and
# perf stat, 1 ms of cycles at 3.6 GHz), 8 s from the load's fifth
# second, divided among the client's WRITE RPCs in the window (256 KiB
# each at the rig's wsize), by round 161's cstages.awk (its "READ" read
# as "WRITE").  The server's nfsd CPUs and rings are counted with perf
# stat in the same window, a WRITE as nfsd counts them.  Leaves
# t2-r<n>/cstages.txt, cleaf-*.txt, client.folded and client.svg, and
# prints the pass's line and the CPU a WRITE.
set -u
n=${1:?profwrite259.sh <run number> [title]}
TITLE=${2:-WRITE pass}
X=/home/serviceadmin/snitm/kernel/linux/NFSD_TCP_WRITE_ZEROCOPY/xeu-rig; cd "$X" || exit 1
. ./common.sh > /dev/null 2>&1
FG=${FG:-/opt/FlameGraph} F=$X/../FLAMEGRAPH
CPERIOD=3600000 CGHZ=3.6 GHZ=2.0 NFSD_CPUS=8-55 RING_CPUS=0-7,56-63
say() { echo "$(date +%T) $*"; }
O=$L/t2-r$n CD=/dev/shm/zc-cw-$n.data
[ -e $O ] && { say "t2-r$n exists"; exit 1; }
(
	W=$O/run/wire-sec.tsv
	for i in $(seq 3000); do [ -f $W ] && [ $(wc -l < $W) -ge 5 ] && break; sleep 0.2; done
	$SSHC "perf record -q -N -a -g -e cycles -c $CPERIOD -o $CD -- sleep 8 > /dev/null 2>&1 & p=\$!
		perf stat -x, -a -e cycles -o $CD.stat -- sleep 8 > /dev/null 2>&1 & q=\$!
		w() { awk '/^proc3 /{print \$10}' /proc/net/rpc/nfs; }
		sleep 0.5; w0=\$(w); t0=\$(date +%s.%N); sleep 8; w1=\$(w); t1=\$(date +%s.%N); wait \$p \$q
		echo writes \$((w1 - w0)) seconds \$(echo \"\$t1 - \$t0\" | bc)" > $O.cwin 2>&1 &
	cp=$!
	perf stat -x, -C $NFSD_CPUS -e cycles -o $O.snfsd -- sleep 8 > /dev/null 2>&1 & q1=$!
	perf stat -x, -C $RING_CPUS -e cycles -o $O.srings -- sleep 8 > /dev/null 2>&1 & q2=$!
	w() { awk '/^proc3 /{print $10}' /proc/net/rpc/nfsd; }
	sleep 0.5; w0=$(w); sleep 8; w1=$(w)
	wait $q1 $q2 $cp
	echo "writes $((w1 - w0))" > $O.swin
) & sp=$!
./write-check.sh $n > $O.log 2>&1
wait $sp
mv $O.cwin $O/cprof-window.txt; mv $O.swin $O/prof-window.txt; mv $O.snfsd $O/stat-nfsd.txt; mv $O.srings $O/stat-rings.txt
CW=$(awk '{print $2}' $O/cprof-window.txt); SW=$(awk '{print $2}' $O/prof-window.txt)
$SSHC "perf script --no-inline --kallsyms=/proc/kallsyms -i $CD -F comm,cpu,ip,sym,dso 2>/dev/null" |
	awk -v reads=$CW -v period=$CPERIOD -v ghz=$CGHZ -v out=$O -f $F/161-client-cost/cstages.awk |
	sed 's/READs/WRITEs/g; s/READ/WRITE/g' > $O/cstages.txt
$SSHC "cat $CD.stat; rm -f $CD $CD.stat" > $O/stat-client.txt
[ -s $O/client.folded ] && $FG/flamegraph.pl --title "t2-r$n client, $TITLE" $O/client.folded > $O/client.svg 2>/dev/null
cyc() { awk -F, '$3 == "cycles" {print $1}' $1; }
say "t2-r$n: $(grep -i 'write check' $O.log | tail -1 | sed 's/.*write check: //')"
say "client: $(head -1 $O/cstages.txt | sed 's/^WRITEs in the window [0-9]*; //'); perf stat $(awk -v c=$(cyc $O/stat-client.txt) -v w=$CW 'BEGIN {printf "%.2f k cycles a WRITE", c / w / 1e3}')"
say "server: $(awk -v a=$(cyc $O/stat-nfsd.txt) -v b=$(cyc $O/stat-rings.txt) -v w=$SW -v g=$GHZ 'BEGIN {printf "us a WRITE from counted cycles at %.1f GHz: nfsd CPUs %.2f, rings %.2f, all %.2f", g, a / w / g / 1e3, b / w / g / 1e3, (a + b) / w / g / 1e3}')"
