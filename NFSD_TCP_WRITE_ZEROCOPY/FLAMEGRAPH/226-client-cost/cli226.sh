#!/bin/bash
# cli226.sh: FLAMEGRAPH round 226 (Mike, 30 November: "yes, start round
# 226 on the client").  Round 225: with the pool's floor fixed the
# server runs at 10.78 to 11.02 us a READ in every second, and IOPS
# (4.48 to 4.63 M) are set by the client: 48 CPUs about 94% busy, at
# 9.33 to 9.54 us of CPU a READ.  Here, whether the client's cost moves
# within a run as the server's did, and where it goes: three
# settled-iops.sh runs of nfs4k.sh at iodepth 96 (RUNTIME=35, so the
# load runs 40 s), the server on sunrpc 7C99 (updates/), and on the
# client, from the load's eighth second: 12 s of perf stat -I 1000 -a
# (cycles, instructions, l2_rqsts.miss, longest_lat_cache.miss) beside
# each second's READs (/proc/net/rpc/nfs), then from second 21, 8 s of
# perf record -a -g at 999 Hz with its READs counted, as round 161's
# profile-client.sh (cstages.awk: stages, and leaves by command).
# Into $L/t2-r<n>/: csec.tsv (second, READs, cycles, IPC, L2 and LLC
# misses a READ), cprof-window.txt, cstages.txt, cleaf-*.txt.
cd /home/serviceadmin/snitm/kernel/linux/NFSD_TCP_WRITE_ZEROCOPY/xeu-rig || exit 1
. ./common.sh > /dev/null 2>&1
G=$L/cli-226; mkdir -p $G; P=../FLAMEGRAPH/161-client-cost; Q=../FLAMEGRAPH/226-client-cost
say() { echo "$(date +%T) $*"; }
n=$(ls -d $L/t2-r[0-9]* 2>/dev/null | sed 's/.*t2-r//' | grep -E '^[0-9]+$' | sort -n | tail -1); N0=$((n + 1))
for i in $(seq $N0 $((N0 + 2))); do [ -e $L/t2-r$i ] && { say "t2-r$i exists"; exit 1; }; done
[ "$(cat /sys/module/sunrpc/srcversion)" = 7C993AE8AB6C048CA7827C0 ] || { say "sunrpc is not 7C99"; exit 1; }
cpu() { echo "$1" | awk '{ for (i = 1; i <= NF; i++) { if ($i == "IOPS") m = $(i - 2); if ($i == "busy") { k++; if (k == 1) s = $(i + 1); if (k == 2) c = $(i + 1) } } sub("%", "", s); sub("%", "", c); printf "%.2f M IOPS, server %.2f us, client %.2f us of CPU a READ", m, s / 100 * 64 / m, c / 100 * 48 / m }'; }
for n in $N0 $((N0 + 1)) $((N0 + 2)); do
	O=$L/t2-r$n D=/dev/shm/zc-c226-$n.data; mkdir -p $O
	(
		W=$O/run/wire-sec.tsv
		for i in $(seq 1500); do [ -f $W ] && [ $(wc -l < $W) -ge 8 ] && break; sleep 0.2; done
		$SSHC "r() { awk '/^proc3 /{print \$9}' /proc/net/rpc/nfs; }
			date +%s.%N > /dev/shm/zc-c226-t0
			perf stat -I 1000 -a -x, -e cycles,instructions,l2_rqsts.miss,longest_lat_cache.miss -o /dev/shm/zc-c226-stat -- sleep 12 > /dev/null 2>&1 & p=\$!
			for s in \$(seq 14); do echo \$(date +%s.%N) \$(r); sleep 1; done > /dev/shm/zc-c226-sec
			wait \$p
			cat /dev/shm/zc-c226-t0; echo ==; cat /dev/shm/zc-c226-sec; echo ==; cat /dev/shm/zc-c226-stat" > $O/csec-raw.txt 2>&1
		$SSHC "perf record -q -N -a -g -e cycles -F 999 -o $D -- sleep 8 > /dev/null 2>&1 & p=\$!
			r() { awk '/^proc3 /{print \$9}' /proc/net/rpc/nfs; }
			sleep 0.5; r0=\$(r); t0=\$(date +%s.%N); sleep 8; r1=\$(r); t1=\$(date +%s.%N); wait \$p
			echo reads \$((r1 - r0)) seconds \$(echo \"\$t1 - \$t0\" | bc)" > $O/cprof-window.txt 2>&1
	) & sp=$!
	./step.sh $G iops-$n env RUNTIME=35 ./settled-iops.sh run ../FLAMEGRAPH/108-4k-randread/nfs4k.sh $n:96 > $G/t2-r$n.log 2>&1
	wait $sp
	python3 -I $Q/csec.py $O/csec-raw.txt > $O/csec.tsv
	R=$(awk '{print $2}' $O/cprof-window.txt)
	$SSHC "perf script --no-inline -i $D -F comm,cpu,ip,sym,dso 2>/dev/null" | awk -v reads=$R -v hz=999 -v out=$O -f $P/cstages.awk > $O/cstages.txt
	$SSHC "rm -f $D"
	line=$(grep -E "t2-r$n 4k" $G/t2-r$n.log | tail -1)
	say "t2-r$n: $(cpu "$line") | client by second, us of CPU a READ: $(awk 'NR > 1 {printf "%s ", $4}' $O/csec.tsv)| L2 misses a READ: $(awk 'NR > 1 {printf "%s ", $6}' $O/csec.tsv)| profile: $(grep -m1 -iE 'us a READ|total' $O/cstages.txt)"
done
./settled.sh audit rest 2>&1 | tail -1
say "cli226 all done"
