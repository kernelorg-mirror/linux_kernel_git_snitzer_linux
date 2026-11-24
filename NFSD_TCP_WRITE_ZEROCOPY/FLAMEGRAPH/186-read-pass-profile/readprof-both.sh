#!/bin/bash
# readprof-both.sh: FLAMEGRAPH round 186, the READ pass profiled on the
# server and on the client (Mike, 24 November: "please profile the READ
# pass on both the server and client to see if there is any apparent
# thing to improve on for the next round", with the marks READ 83 GB/s,
# WRITE 78 GB/s and 4.0 M IOPS, reliably).  Two read-check.sh passes at
# RUNTIME=55, each host profiled in its own so that neither profile's
# cost is in the other's figures; not passes of record:
# - t2-r1616: twoport's PROFILE=1 on the server (perf stat of the
#   rings' CPUs and nfsd's, then a cycles profile and an LLC-miss
#   profile by symbol for each group, with callers);
# - t2-r1617: from the load's 25th second, 8 s of perf record -a -g at
#   999 Hz on the client (/dev/shm/zc-c186-1617.data there), its NFS
#   READs counted beside it; round 161's cstages.awk charges each sample
#   to a stage, into $L/t2-r1617/cstages.txt, cleaf-*.txt, client.svg.
# sunrpc EF5C, nfsd 3B32, the settled setting.
set -u
X=/home/serviceadmin/snitm/kernel/linux/NFSD_TCP_WRITE_ZEROCOPY/xeu-rig; cd "$X" || exit 1
. ./common.sh > /dev/null 2>&1
P=../FLAMEGRAPH/161-client-cost FG=${FG:-/opt/FlameGraph}
say() { echo "$(date +%T) $*"; }
for n in 1616 1617; do [ -e $L/t2-r$n ] && { say "t2-r$n exists"; exit 1; }; done
[ "$(cat /sys/module/sunrpc/srcversion)" = EF5C4F276ACB7ADF5A4CCA3 ] || { say "sunrpc is not EF5C"; exit 1; }
say "t2-r1616: READ pass, the server profiled"
PROFILE=1 RUNTIME=55 ./read-check.sh 1616
say "t2-r1616 $(grep -E '^drives of|^server CPUs busy|^client CPUs busy' $L/t2-r1616/run/summary.txt 2>/dev/null | tr '\n' ' ')"

n=1617 O=$L/t2-r1617 D=/dev/shm/zc-c186-1617.data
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
RUNTIME=55 ./read-check.sh $n
wait
R=$(awk '{print $2}' $O/cprof-window.txt)
$SSHC "perf script --no-inline -i $D -F comm,cpu,ip,sym,dso 2>/dev/null" | awk -v reads=$R -v hz=999 -v out=$O -f $P/cstages.awk > $O/cstages.txt
[ -s $O/client.folded ] && $FG/flamegraph.pl --title "t2-r$n client, READ pass" $O/client.folded > $O/client.svg 2>/dev/null
cat $O/cprof-window.txt $O/cstages.txt
say "t2-r$n $(grep -E '^drives of|^server CPUs busy|^client CPUs busy' $O/run/summary.txt 2>/dev/null | tr '\n' ' ')"
say "after: $(./settled.sh audit rest 2>&1 | tail -1)"
say "readprof-both all done"
