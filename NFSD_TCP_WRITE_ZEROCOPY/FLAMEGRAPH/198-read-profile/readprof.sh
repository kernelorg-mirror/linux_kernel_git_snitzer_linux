#!/bin/bash
# readprof.sh: FLAMEGRAPH round 198 (Mike, 26 November: "yes, collect a
# READ profile to pick the next round").  Three read-check.sh passes at
# RUNTIME=55, each measured in its own so that no probe's cost is in
# another's figures; not passes of record:
# - t2-r1704: from the load's 25th second, 8 s of perf record -a -g at
#   999 Hz on the server (/dev/shm/zc-s198-1704.data), its READs
#   counted beside it, each sample charged to a stage by round 160's
#   stages.awk, into $L/t2-r1704/stages.txt, leaf-*.txt and the svgs;
# - t2-r1705: the same on the client (/dev/shm/zc-c198-1705.data
#   there), charged by round 161's cstages.awk, as round 186's t2-r1617;
# - t2-r1706: round 186's frame.sh, unprofiled, framed against fio and
#   iperf3 (memory, cache fills, the sockets' queues, the drives' reads
#   in flight).
# sunrpc EF5C, nfsd 3B32, the settled setting.
set -u
X=/home/serviceadmin/snitm/kernel/linux/NFSD_TCP_WRITE_ZEROCOPY/xeu-rig; cd "$X" || exit 1
. ./common.sh > /dev/null 2>&1
FG=${FG:-/opt/FlameGraph}
say() { echo "$(date +%T) $*"; }
for n in 1704 1705 1706; do [ -e $L/t2-r$n ] && { say "t2-r$n exists"; exit 1; }; done
[ "$(cat /sys/kernel/kexec_crash_loaded)" = 1 ] || { say "kdump not armed"; exit 1; }
[ "$(ss -Htn state established '( sport = :2049 )' | wc -l)" = 0 ] || { say "a client is connected"; exit 1; }
[ "$(cat /sys/module/sunrpc/srcversion)" = EF5C4F276ACB7ADF5A4CCA3 ] || { say "sunrpc is not EF5C"; exit 1; }
./settled.sh audit rest 2>&1 | tail -1 | grep -q 'the settled setting' || { say "not settled"; exit 1; }
sum() { grep -E '^drives of|^server CPUs busy|^client CPUs busy' $L/t2-r$1/run/summary.txt 2>/dev/null | tr '\n' ' '; }

n=1704 O=$L/t2-r1704 D=/dev/shm/zc-s198-1704.data
say "t2-r$n: READ pass, the server profiled"
mkdir -p $O
reads() { awk '/^proc3 /{print $9}' /proc/net/rpc/nfsd; }
(
	W=$O/run/wire-sec.tsv
	for i in $(seq 3000); do [ -f $W ] && [ $(wc -l < $W) -ge 25 ] && break; sleep 0.2; done
	perf record -q -N -a -g -e cycles -F 999 -o $D -- sleep 8 > /dev/null 2>&1 & ppid=$!
	sleep 0.5; r0=$(reads); t0=$(date +%s.%N); sleep 8; r1=$(reads); t1=$(date +%s.%N)
	wait $ppid
	echo "reads $((r1 - r0)) seconds $(echo "$t1 - $t0" | bc)" > $O/prof-window.txt
) &
RUNTIME=55 ./read-check.sh $n | grep 'check:'
wait
R=$(awk '{print $2}' $O/prof-window.txt)
perf script --kallsyms=/proc/kallsyms -i $D -F comm,cpu,ip,sym 2>/dev/null | awk -v reads=$R -v hz=999 -v out=$O -f ../FLAMEGRAPH/160-read-cost/stages.awk > $O/stages.txt
for g in nfsd rings; do
	[ -s $O/$g.folded ] && $FG/flamegraph.pl --title "t2-r$n $g CPUs, READ pass" $O/$g.folded > $O/$g.svg 2>/dev/null
done
say "t2-r$n $(cat $O/prof-window.txt) | $(sum $n)"

n=1705 O=$L/t2-r1705 D=/dev/shm/zc-c198-1705.data
say "t2-r$n: READ pass, the client profiled"
mkdir -p $O
(
	W=$O/run/wire-sec.tsv
	for i in $(seq 3000); do [ -f $W ] && [ $(wc -l < $W) -ge 25 ] && break; sleep 0.2; done
	$SSHC "perf record -q -N -a -g -e cycles -F 999 -o $D -- sleep 8 > /dev/null 2>&1 & p=\$!
		r() { awk '/^proc3 /{print \$9}' /proc/net/rpc/nfs; }
		sleep 0.5; r0=\$(r); t0=\$(date +%s.%N); sleep 8; r1=\$(r); t1=\$(date +%s.%N); wait \$p
		echo reads \$((r1 - r0)) seconds \$(echo \"\$t1 - \$t0\" | bc)" > $O/cprof-window.txt 2>&1
) &
RUNTIME=55 ./read-check.sh $n | grep 'check:'
wait
R=$(awk '{print $2}' $O/cprof-window.txt)
$SSHC "perf script --no-inline -i $D -F comm,cpu,ip,sym,dso 2>/dev/null" | awk -v reads=$R -v hz=999 -v out=$O -f ../FLAMEGRAPH/161-client-cost/cstages.awk > $O/cstages.txt
[ -s $O/client.folded ] && $FG/flamegraph.pl --title "t2-r$n client, READ pass" $O/client.folded > $O/client.svg 2>/dev/null
say "t2-r$n $(cat $O/cprof-window.txt) | $(sum $n)"

say "t2-r1706: READ pass, framed"
../FLAMEGRAPH/186-read-pass-profile/frame.sh 1706 2>&1 | grep -E 'check:| DMA '
say "t2-r1706 $(sum 1706)"
say "after: $(./settled.sh audit rest 2>&1 | tail -1)"
say "readprof all done"
