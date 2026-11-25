#!/bin/bash
# wprofile.sh <n>: FLAMEGRAPH round 195, step 12 (Mike, 25 November:
# "then collect a profile of this workload to pick the next round").
# One write-check.sh pass, WARM=5 RUNTIME=20 so the record falls inside
# the full-rate seconds, on the stack loaded (the record hold, sunrpc
# 6526, after checks-hold.sh), and from the run's sixth second 8 s of
# perf record -a -g at 999 Hz on the server (/dev/shm/zc-w195-<n>.data,
# kept), the WRITEs counted over the same 8 s.  As round 160's
# profile.sh for READs: each sample goes to the first frame from the
# leaf up that stages-w.awk names, and samples / 999 / WRITEs is us a
# WRITE, nfsd's CPUs (8-55) and the rings' (0-7, 56-63) apart.  Into
# $L/t2-r<n>/: stages.txt, leaf-nfsd.txt and leaf-rings.txt, nfsd.svg
# and rings.svg with their .folded stacks.  The probe costs the run some
# rate: the pass's GB/s is not a check of the stack.
cd /home/serviceadmin/snitm/kernel/linux/NFSD_TCP_WRITE_ZEROCOPY/xeu-rig || exit 1
. ./common.sh
n=${1:?wprofile.sh <n>}
O=$L/t2-r$n; D=/dev/shm/zc-w195-$n.data; P=../FLAMEGRAPH/195-write-depth; FG=${FG:-/opt/FlameGraph}
[ -e $O ] && { echo "t2-r$n exists"; exit 1; }
mkdir -p $O
writes() { awk '/^proc3 /{print $10}' /proc/net/rpc/nfsd; }
(
	W=$O/run/wire-sec.tsv
	for i in $(seq 1500); do [ -f $W ] && [ $(wc -l < $W) -ge 6 ] && break; sleep 0.2; done
	perf record -q -N -a -g -e cycles -F 999 -o $D -- sleep 8 > /dev/null 2>&1 & ppid=$!
	sleep 0.5; w0=$(writes); t0=$(date +%s.%N); sleep 8; w1=$(writes); t1=$(date +%s.%N)
	wait $ppid
	echo "writes $((w1 - w0)) seconds $(echo "$t1 - $t0" | bc)" > $O/prof-window.txt
) &
WARM=5 RUNTIME=20 ./write-check.sh $n; rc=$?
wait
R=$(awk '{print $2}' $O/prof-window.txt)
[ "${R:-0}" -gt 0 ] && [ -s $D ] || { echo "t2-r$n: no profile"; exit 1; }
# Module code named from /proc/kallsyms, as in round 160 (round 177):
# right while no module is reloaded between the record and this.
perf script --kallsyms=/proc/kallsyms -i $D -F comm,cpu,ip,sym 2>/dev/null | awk -v reads=$R -v hz=999 -v out=$O -f $P/stages-w.awk > $O/stages.txt
for g in nfsd rings; do
	[ -s $O/$g.folded ] && $FG/flamegraph.pl --title "t2-r$n $g CPUs, two-port WRITE" $O/$g.folded > $O/$g.svg 2>/dev/null
done
cat $O/stages.txt
exit $rc
