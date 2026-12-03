#!/bin/bash
# prof236.sh: FLAMEGRAPH round 236, one READ pass on server build 558
# with client build 559, both hosts profiled (Mike, 1 December: "run a
# READ pass with profiling so we might see if there is something new
# worth fixing in a new round").  A READ pass at RUNTIME=55 and, from
# the load's 25th second, 8 s of perf record -a -g at 999 Hz on the
# server and on the client at once, each with its READs counted: the
# server's charged to stages by round 160's stages.awk (as round 200's
# t2-r1724), the client's by round 161's cstages.awk (as round 233's
# t2-r2030), leaves and flame graphs for each.  Both perf data files in
# /dev/shm, not on root.
X=/home/serviceadmin/snitm/kernel/linux/NFSD_TCP_WRITE_ZEROCOPY/xeu-rig; cd "$X" || exit 1
. ./common.sh > /dev/null 2>&1
FG=${FG:-/opt/FlameGraph}
G=$L/prof-236; mkdir -p $G
say() { echo "$(date +%T) $*"; }
[ "$(cat /sys/kernel/kexec_crash_loaded)" = 1 ] || { say "kdump not armed"; exit 1; }
n=$(ls -d $L/t2-r[0-9]* 2>/dev/null | sed 's/.*t2-r//' | grep -E '^[0-9]+$' | sort -n | tail -1); n=$((n + 1))
[ -e $L/t2-r$n ] && { say "t2-r$n exists"; exit 1; }
O=$L/t2-r$n D=/dev/shm/zc-s236-$n.data CD=/dev/shm/zc-c236-$n.data; mkdir -p $O
./settled.sh audit rest > $G/audit-$n.txt 2>&1
tail -1 $G/audit-$n.txt | grep -q 'the settled setting' || { say "t2-r$n: $(tail -1 $G/audit-$n.txt); stop"; exit 1; }
reads() { awk '/^proc3 /{print $9}' /proc/net/rpc/nfsd; }
(
	W=$O/run/wire-sec.tsv
	for i in $(seq 3000); do [ -f $W ] && [ $(wc -l < $W) -ge 25 ] && break; sleep 0.2; done
	$SSHC "perf record -q -N -a -g -e cycles -F 999 -o $CD -- sleep 8 > /dev/null 2>&1 & p=\$!
		r() { awk '/^proc3 /{print \$9}' /proc/net/rpc/nfs; }
		sleep 0.5; r0=\$(r); t0=\$(date +%s.%N); sleep 8; r1=\$(r); t1=\$(date +%s.%N); wait \$p
		echo reads \$((r1 - r0)) seconds \$(echo \"\$t1 - \$t0\" | bc)" > $O/cprof-window.txt 2>&1 &
	cp=$!
	perf record -q -N -a -g -e cycles -F 999 -o $D -- sleep 8 > /dev/null 2>&1 & pp=$!
	sleep 0.5; r0=$(reads); t0=$(date +%s.%N); sleep 8; r1=$(reads); t1=$(date +%s.%N)
	wait $pp; wait $cp
	echo "reads $((r1 - r0)) seconds $(echo "$t1 - $t0" | bc)" > $O/prof-window.txt
) & sp=$!
RUNTIME=55 ./read-check.sh $n > $G/t2-r$n.log 2>&1
wait $sp
R=$(awk '{print $2}' $O/prof-window.txt)
perf script --kallsyms=/proc/kallsyms -i $D -F comm,cpu,ip,sym 2>/dev/null | awk -v reads=$R -v hz=999 -v out=$O -f ../FLAMEGRAPH/160-read-cost/stages.awk > $O/stages.txt
rm -f $D
for g in nfsd rings; do
	[ -s $O/$g.folded ] && $FG/flamegraph.pl --title "t2-r$n server 558 $g CPUs, READ pass" $O/$g.folded > $O/$g.svg 2>/dev/null
done
CR=$(awk '{print $2}' $O/cprof-window.txt)
$SSHC "perf script --no-inline -i $CD -F comm,cpu,ip,sym,dso 2>/dev/null" | awk -v reads=$CR -v hz=999 -v out=$O -f ../FLAMEGRAPH/161-client-cost/cstages.awk > $O/cstages.txt
$SSHC "rm -f $CD"
[ -s $O/client.folded ] && $FG/flamegraph.pl --title "t2-r$n client 559, READ pass" $O/client.folded > $O/client.svg 2>/dev/null
dr=$(grep -h 'drives of' $O/run/drives.txt 2>/dev/null | sed 's/drives of \(.\) .*reading \([0-9.]* to [0-9.]*\).*/\1 \2/' | paste -sd',')
say "t2-r$n: $(grep 'read check' $G/t2-r$n.log | tail -1 | sed 's/.*read check: //') | drives $dr"
say "server: $(head -1 $O/stages.txt)"
say "client: $(head -1 $O/cstages.txt)"
./settled.sh audit rest 2>&1 | tail -1
say "prof236 all done"
