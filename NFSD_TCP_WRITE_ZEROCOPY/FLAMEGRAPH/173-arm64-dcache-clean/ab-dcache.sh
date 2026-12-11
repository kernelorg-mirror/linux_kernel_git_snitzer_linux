#!/bin/bash
# ab-dcache.sh: FLAMEGRAPH round 173, SUNRPC's flush_dcache_page() skipped
# on I/D-coherent arm64 (Mike, 20 November: "introduce a wrapper that all
# of SUNRPC can use so that we can test the win in terms of a sunrpc only
# change first").  The stack from the tip, round 172's batch (kept, its
# switch at Y) and bcfe43b0cf3e1's wrapper, built with build-svcstack.sh
# into /dev/shm/zc-svcstack-dcache and swapped into build 545's updates/
# over round 172's (to go back: STACK=/dev/shm/zc-svcstack-batch/stack
# SUNRPC_KO=none ./swap-sunrpc.sh).  N is sunrpc.rpc_flush_dcache_skip_ab
# N (flush_dcache_page() as before), Y skips it.  Round 165's
# profile-net.sh at N (t2-r1307) and Y (t2-r1308); then N Y N Y N Y IOPS
# runs, t2-r1309 to r1314, each with round 172's slow-X capture: every
# connection's ss -tin at the window's start and 8 s later, and the
# run's rtc_stats delta, in $L/t2-r<n>/conn/; then the WRITE and READ
# passes at Y (t2-r1315, r1316).  The switch is left at Y.
cd /home/serviceadmin/snitm/kernel/linux/NFSD_TCP_WRITE_ZEROCOPY/xeu-rig || exit 1
. ./common.sh > /dev/null 2>&1
G=/var/tmp/zc-run-logs/545; B=/dev/shm/zc-svcstack-dcache
PRM=/sys/module/sunrpc/parameters/rpc_flush_dcache_skip_ab
RS=/sys/kernel/debug/nfsd/rtc_stats
say() { echo "$(date +%T) $*"; }
for n in $(seq 1307 1316); do [ -e $L/t2-r$n ] && { say "t2-r$n exists"; exit 1; }; done
[ "$(cat /sys/kernel/kexec_crash_loaded)" = 1 ] || { say "kdump not armed"; exit 1; }
[ "$(ss -Htn state established '( sport = :2049 )' | wc -l)" = 0 ] || { say "NFS connections are up"; exit 1; }
say "tree $(git -C ../.. log --oneline -1 -- net/sunrpc include/linux/sunrpc)"
say "running: sunrpc $(cat /sys/module/sunrpc/srcversion), nfsd $(cat /sys/module/nfsd/srcversion)"
./step.sh $G swap-dcache env STACK=$B/stack SUNRPC_KO=none ./swap-sunrpc.sh > /dev/null 2>&1; tail -6 $G/swap-dcache.out | sed 's/^/    /'
say "now: sunrpc $(cat /sys/module/sunrpc/srcversion) (built $(modinfo -F srcversion $B/stack/sunrpc.ko)), nfsd $(cat /sys/module/nfsd/srcversion)"
[ "$(cat /sys/module/sunrpc/srcversion)" = "$(modinfo -F srcversion $B/stack/sunrpc.ko)" ] && [ -e $PRM ] || { say "the new sunrpc is not loaded"; exit 1; }
say "batch switch $(cat /sys/module/sunrpc/parameters/svc_rtc_send_batch_ab); $(./settled.sh apply 2>&1 | tail -1)"
for x in 1307:N 1308:Y; do
	n=${x%:*}; echo ${x#*:} > $PRM
	say "t2-r$n profile at skip $(cat $PRM)"
	../FLAMEGRAPH/165-server-net/profile-net.sh $n > $G/t2-r$n.prof.log 2>&1
	grep -E "t2-r$n 4k" $G/t2-r$n.prof.log | tail -1 | cut -d' ' -f2- | sed 's/ | files[^|]*//'
	grep -E '^READs|^TCP/IP send|^RPC receive' $L/t2-r$n/stages.txt
	grep 'flush_dcache' $L/t2-r$n/nfsd.folded | awk -v R=$(awk '{print $2}' $L/t2-r$n/prof-window.txt) '{s+=$NF} END{printf "  samples under flush_dcache_*: %.4f us a READ (raw)\n", s/999/R*1e6}'
done
conn() {	# conn <n>: two snapshots of every connection inside the run's window
	local O=$L/t2-r$1/conn W=$L/t2-r$1/run/wire-sec.tsv i
	for i in $(seq 1500); do [ -f $W ] && [ $(wc -l < $W) -ge 8 ] && break; sleep 0.2; done
	mkdir -p $O; ss -tin '( sport = :2049 )' > $O/ss.0; date +%s.%N > $O/t.0
	sleep 8; ss -tin '( sport = :2049 )' > $O/ss.1; date +%s.%N > $O/t.1
}
for x in 1309:N 1310:Y 1311:N 1312:Y 1313:N 1314:Y; do
	n=${x%:*}; echo ${x#*:} > $PRM
	say "t2-r$n arm skip $(cat $PRM)"
	cat $RS > /dev/shm/zc-rs.0
	conn $n &
	line=$(./settled-iops.sh run ../FLAMEGRAPH/108-4k-randread/nfs4k.sh $n:96 2>&1 | grep -E "t2-r$n 4k" | tail -1)
	wait
	cat $RS > /dev/shm/zc-rs.1
	join /dev/shm/zc-rs.0 /dev/shm/zc-rs.1 | awk '{print $1, $3 - $2}' > $L/t2-r$n/conn/rtc_stats.delta
	echo "$line" | cut -d' ' -f2- | sed 's/ | files[^|]*//'
	echo "$line" | awk -v n=$n '{ for (i = 1; i <= NF; i++) { if ($i == "IOPS") m = $(i - 2); if ($i == "busy") { k++; if (k == 1) s = $(i + 1); if (k == 2) c = $(i + 1) } } sub("%", "", s); sub("%", "", c); printf "t2-r%s: server %.2f us, client %.2f us of CPU a READ\n", n, s / 100 * 64 / m, c / 100 * 48 / m }'
	awk '{v[$1]=$2} END{printf "  replies/pass %.2f budget_exhausted %d send_nospace %d\n", v["sends"]/v["send_batches"], v["budget_exhausted"], v["send_nospace"]}' $L/t2-r$n/conn/rtc_stats.delta
done
echo Y > $PRM
say "the WRITE pass t2-r1315 at skip $(cat $PRM): $(./write-check.sh 1315 2>&1 | grep 'write check' | tail -1)"
say "the READ pass t2-r1316 at skip $(cat $PRM): $(./read-check.sh 1316 2>&1 | grep 'read check' | tail -1)"
say "after: skip $(cat $PRM), batch $(cat /sys/module/sunrpc/parameters/svc_rtc_send_batch_ab); $(./settled.sh audit rest 2>&1 | tail -1)"
say "ab-dcache all done"
