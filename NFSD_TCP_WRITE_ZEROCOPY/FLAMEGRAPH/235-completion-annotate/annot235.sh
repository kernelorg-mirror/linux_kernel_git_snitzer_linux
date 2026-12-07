#!/bin/bash
# annot235.sh: FLAMEGRAPH round 235 (Mike, 1 December: "yes, run the
# annotate profile on 554 then 559").  nfs_direct_read_completion is the
# same machine code on client builds 554 and 559 but costs twice as much
# on 559 (round 234: 0.69% of the client's samples against 1.34 to
# 1.38%).  One READ pass at RUNTIME=55 on the client's running kernel,
# and from the load's 25th second 8 s of perf record -a at 999 Hz on the
# client (no call graphs), kept in /root/zc-perf-235/ there.  Then:
# perf annotate of nfs_direct_read_completion (which instructions take
# its samples), and every sample's CPU and command, so the function's
# samples, the kworkers' and fio's can be set against the client's two
# NUMA nodes (CPUs 0-23 and 24-47).  No kprobe or tracepoint.
X=/home/serviceadmin/snitm/kernel/linux/NFSD_TCP_WRITE_ZEROCOPY/xeu-rig; cd "$X" || exit 1
. ./common.sh > /dev/null 2>&1
G=$L/annot-235; mkdir -p $G
say() { echo "$(date +%T) $*"; }
K=$($SSHC uname -r) || { say "client not reachable"; exit 1; }
export EXP_CLI_KERNEL=$K
b=$(echo $K | grep -oE 'hs\.[0-9]+' | cut -d. -f2)
n=$(ls -d $L/t2-r[0-9]* 2>/dev/null | sed 's/.*t2-r//' | grep -E '^[0-9]+$' | sort -n | tail -1); n=$((n + 1))
[ -e $L/t2-r$n ] && { say "t2-r$n exists"; exit 1; }
./settled.sh audit rest > $G/audit-$n.txt 2>&1
tail -1 $G/audit-$n.txt | grep -q 'the settled setting' || { say "t2-r$n: $(tail -1 $G/audit-$n.txt); stop"; exit 1; }
O=$L/t2-r$n D=/root/zc-perf-235/t2-r$n-$b.data; mkdir -p $O
$SSHC "mkdir -p /root/zc-perf-235"
(
	W=$O/run/wire-sec.tsv
	for i in $(seq 3000); do [ -f $W ] && [ $(wc -l < $W) -ge 25 ] && break; sleep 0.2; done
	$SSHC "perf record -q -a -e cycles -F 999 -o $D -- sleep 8 > /dev/null 2>&1" > $O/aprof-window.txt 2>&1
) & sp=$!
RUNTIME=55 ./read-check.sh $n > $G/t2-r$n.log 2>&1
wait $sp
$SSHC "perf annotate --stdio -i $D -s nfs_direct_read_completion 2>/dev/null" > $O/annotate-completion.txt
$SSHC "perf script -i $D -F comm,cpu,ip,sym 2>/dev/null" | awk -v out=$O '
	{ c = $2; gsub(/[\[\]]/, "", c); node = (c + 0 < 24) ? 0 : 1; s = $NF; cm = $1
	  k = (cm ~ /^fio/) ? "fio" : (cm ~ /^kworker/) ? "kworker" : "other"
	  all[k, node]++; tot++
	  if (s == "nfs_direct_read_completion") { f[node]++; ft++; fc[c]++ } }
	END {
	  printf "samples %d; nfs_direct_read_completion %d (%.3f%%)\n", tot, ft, 100 * ft / tot
	  printf "nfs_direct_read_completion by node: 0 %d, 1 %d\n", f[0], f[1]
	  for (k in all) { split(k, a, SUBSEP); printf "%s node %s: %d\n", a[1], a[2], all[k] }
	  for (c in fc) printf "cpu %s %d\n", c, fc[c] > out "/completion-cpus.txt" }' > $O/nodes.txt
dr=$(grep -h 'drives of' $O/run/drives.txt 2>/dev/null | sed 's/drives of \(.\) .*reading \([0-9.]* to [0-9.]*\).*/\1 \2/' | paste -sd',')
say "t2-r$n client $b: $(grep 'read check' $G/t2-r$n.log | tail -1 | sed 's/.*read check: //') | drives $dr | $(head -1 $O/nodes.txt)"
./settled.sh audit rest 2>&1 | tail -1
say "annot235 $b done"
