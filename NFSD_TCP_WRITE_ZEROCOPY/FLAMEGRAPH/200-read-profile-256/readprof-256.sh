#!/bin/bash
# readprof-256.sh: FLAMEGRAPH round 200 (Mike, 26 November: "lets do a
# profile runs on both the server and client and see if with 256 the
# client has revealed some new area to explore as the next round"), with
# the client's RX rings settled at 256 (round 199).  Round 198's three
# READ passes at RUNTIME=55, each measured on its own, none of record:
# t2-r1724 the server's samples charged to stages, t2-r1725 the
# client's, t2-r1726 round 186's frame.sh with, beside it, 5 s of the
# client's memory (uncore_imc CAS counts) from the load's 20th second.
set -u
X=/home/serviceadmin/snitm/kernel/linux/NFSD_TCP_WRITE_ZEROCOPY/xeu-rig; cd "$X" || exit 1
. ./common.sh > /dev/null 2>&1
FG=${FG:-/opt/FlameGraph}
say() { echo "$(date +%T) $*"; }
for n in 1724 1725 1726; do [ -e $L/t2-r$n ] && { say "t2-r$n exists"; exit 1; }; done
[ "$(cat /sys/kernel/kexec_crash_loaded)" = 1 ] || { say "kdump not armed"; exit 1; }
[ "$(ss -Htn state established '( sport = :2049 )' | wc -l)" = 0 ] || { say "a client is connected"; exit 1; }
[ "$(cat /sys/module/sunrpc/srcversion)" = EF5C4F276ACB7ADF5A4CCA3 ] || { say "sunrpc is not EF5C"; exit 1; }
./settled.sh audit rest 2>&1 | tail -1 | grep -q 'the settled setting' || { say "not settled"; exit 1; }
sum() { grep -E '^drives of|^server CPUs busy|^client CPUs busy' $L/t2-r$1/run/summary.txt 2>/dev/null | tr '\n' ' '; }

n=1724 O=$L/t2-r1724 D=/dev/shm/zc-s200-1724.data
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

n=1725 O=$L/t2-r1725 D=/dev/shm/zc-c200-1725.data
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

say "t2-r1726: READ pass, framed"
(
	W=$L/t2-r1726/run/wire-sec.tsv
	for i in $(seq 3000); do [ -f $W ] && [ $(wc -l < $W) -ge 20 ] && break; sleep 0.2; done
	$SSHC "perf stat -a -x, -e uncore_imc/cas_count_read/,uncore_imc/cas_count_write/ -- sleep 5 2>&1" > $L/t2-r1726/cli-mem.txt
) &
../FLAMEGRAPH/186-read-pass-profile/frame.sh 1726 2>&1 | grep -E 'check:| DMA '
wait
say "t2-r1726 client memory $(awk -F, '/cas_count_read/ {r = $1} /cas_count_write/ {w = $1} END {printf "reads %.1f, writes %.1f GB/s", r * 1.048576 / 5 / 1000, w * 1.048576 / 5 / 1000}' $L/t2-r1726/cli-mem.txt)"
say "t2-r1726 $(sum 1726)"
say "after: $(./settled.sh audit rest 2>&1 | tail -1)"
say "readprof-256 all done"
