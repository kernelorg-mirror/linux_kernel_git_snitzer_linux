#!/bin/bash
# cprof233.sh: FLAMEGRAPH round 233, the client's profile in a READ pass
# on build 559 (Mike, 1 December: "I think we need to assume there is a
# performance regression in the flurry of changes from the rebase to
# v7.3.7 and the merging of NFS client updates.  So let's do a profile
# run to see if perf is reporting a new outlier that the 554 didn't
# show").  Round 200's client step (readprof-256.sh, t2-r1725) unchanged:
# a READ pass at RUNTIME=55, and from the load's 25th second 8 s of perf
# record -a -g at 999 Hz on the client with its READs counted, charged
# to stages by round 161's cstages.awk, leaves by command, a flame
# graph.  Two passes, so a pass with the drives slow and one fast may
# both be caught.  No kprobe or tracepoint.
X=/home/serviceadmin/snitm/kernel/linux/NFSD_TCP_WRITE_ZEROCOPY/xeu-rig; cd "$X" || exit 1
. ./common.sh > /dev/null 2>&1
FG=${FG:-/opt/FlameGraph}
G=$L/cprof-233; mkdir -p $G
say() { echo "$(date +%T) $*"; }
n=$(ls -d $L/t2-r[0-9]* 2>/dev/null | sed 's/.*t2-r//' | grep -E '^[0-9]+$' | sort -n | tail -1); N0=$((n + 1))
for i in $N0 $((N0 + 1)); do [ -e $L/t2-r$i ] && { say "t2-r$i exists"; exit 1; }; done
for n in $N0 $((N0 + 1)); do
	O=$L/t2-r$n D=/dev/shm/zc-c233-$n.data; mkdir -p $O
	./settled.sh audit rest > $G/audit-$n.txt 2>&1
	tail -1 $G/audit-$n.txt | grep -q 'the settled setting' || { say "t2-r$n: $(tail -1 $G/audit-$n.txt); stop"; exit 1; }
	(
		W=$O/run/wire-sec.tsv
		for i in $(seq 3000); do [ -f $W ] && [ $(wc -l < $W) -ge 25 ] && break; sleep 0.2; done
		$SSHC "perf record -q -N -a -g -e cycles -F 999 -o $D -- sleep 8 > /dev/null 2>&1 & p=\$!
			r() { awk '/^proc3 /{print \$9}' /proc/net/rpc/nfs; }
			sleep 0.5; r0=\$(r); t0=\$(date +%s.%N); sleep 8; r1=\$(r); t1=\$(date +%s.%N); wait \$p
			echo reads \$((r1 - r0)) seconds \$(echo \"\$t1 - \$t0\" | bc)" > $O/cprof-window.txt 2>&1
	) & sp=$!
	RUNTIME=55 ./read-check.sh $n > $G/t2-r$n.log 2>&1
	wait $sp
	R=$(awk '{print $2}' $O/cprof-window.txt)
	$SSHC "perf script --no-inline -i $D -F comm,cpu,ip,sym,dso 2>/dev/null" | awk -v reads=$R -v hz=999 -v out=$O -f ../FLAMEGRAPH/161-client-cost/cstages.awk > $O/cstages.txt
	$SSHC "rm -f $D"
	[ -s $O/client.folded ] && $FG/flamegraph.pl --title "t2-r$n client 559, READ pass" $O/client.folded > $O/client.svg 2>/dev/null
	dr=$(grep -h 'drives of' $O/run/drives.txt 2>/dev/null | sed 's/drives of \(.\) .*reading \([0-9.]* to [0-9.]*\).*/\1 \2/' | paste -sd',')
	say "t2-r$n: $(grep 'read check' $G/t2-r$n.log | tail -1 | sed 's/.*read check: //') | drives $dr | $(head -1 $O/cstages.txt)"
done
./settled.sh audit rest 2>&1 | tail -1
say "cprof233 all done"
