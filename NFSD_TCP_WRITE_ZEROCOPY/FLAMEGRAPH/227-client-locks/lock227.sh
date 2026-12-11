#!/bin/bash
# lock227.sh: FLAMEGRAPH round 227 (Mike, 30 November: "yes, start round
# 227 for the lock callers").  Round 226: the client's cost a READ is
# steady (9.45 to 9.52 us), and its largest leaf is the spin lock,
# 1.58 us a READ (_raw_spin_lock 0.95, _bh 0.25, _irqsave 0.15, the slow
# path 0.23); cstages.awk charges a lock to its caller's stage, so which
# locks they are is not named.  Here two settled-iops.sh runs of nfs4k.sh
# at iodepth 96, as round 226's (RUNTIME=35, the server on sunrpc 7C99),
# each with 8 s from the load's eighth second of perf record -a -g at
# 999 Hz on the client, its READs counted beside it; the perf.data kept in
# the client's /dev/shm until locks227.awk has read it, then removed.
# locks227.awk takes every sample whose leaf is a spin lock (or its slow
# path) and charges it to the first caller up the chain that is not lock
# code (lock_sock_nested, __lock_sock, the _raw_ and queued_ functions),
# with that caller's own caller beside it.  Into $L/t2-r<n>/: locks.txt,
# cprof-window.txt.
cd /home/serviceadmin/snitm/kernel/linux/NFSD_TCP_WRITE_ZEROCOPY/xeu-rig || exit 1
. ./common.sh > /dev/null 2>&1
G=$L/locks-227; mkdir -p $G; Q=../FLAMEGRAPH/227-client-locks
say() { echo "$(date +%T) $*"; }
n=$(ls -d $L/t2-r[0-9]* 2>/dev/null | sed 's/.*t2-r//' | grep -E '^[0-9]+$' | sort -n | tail -1); N0=$((n + 1))
for i in $N0 $((N0 + 1)); do [ -e $L/t2-r$i ] && { say "t2-r$i exists"; exit 1; }; done
[ "$(cat /sys/module/sunrpc/srcversion)" = 7C993AE8AB6C048CA7827C0 ] || { say "sunrpc is not 7C99"; exit 1; }
cpu() { echo "$1" | awk '{ for (i = 1; i <= NF; i++) { if ($i == "IOPS") m = $(i - 2); if ($i == "busy") { k++; if (k == 1) s = $(i + 1); if (k == 2) c = $(i + 1) } } sub("%", "", s); sub("%", "", c); printf "%.2f M IOPS, server %.2f us, client %.2f us of CPU a READ", m, s / 100 * 64 / m, c / 100 * 48 / m }'; }
for n in $N0 $((N0 + 1)); do
	O=$L/t2-r$n D=/dev/shm/zc-c227-$n.data; mkdir -p $O
	(
		W=$O/run/wire-sec.tsv
		for i in $(seq 1500); do [ -f $W ] && [ $(wc -l < $W) -ge 8 ] && break; sleep 0.2; done
		$SSHC "perf record -q -N -a -g -e cycles -F 999 -o $D -- sleep 8 > /dev/null 2>&1 & p=\$!
			r() { awk '/^proc3 /{print \$9}' /proc/net/rpc/nfs; }
			sleep 0.5; r0=\$(r); t0=\$(date +%s.%N); sleep 8; r1=\$(r); t1=\$(date +%s.%N); wait \$p
			echo reads \$((r1 - r0)) seconds \$(echo \"\$t1 - \$t0\" | bc)" > $O/cprof-window.txt 2>&1
	) & sp=$!
	./step.sh $G iops-$n env RUNTIME=35 ./settled-iops.sh run ../FLAMEGRAPH/108-4k-randread/nfs4k.sh $n:96 > $G/t2-r$n.log 2>&1
	wait $sp
	R=$(awk '{print $2}' $O/cprof-window.txt)
	$SSHC "perf script --no-inline -i $D -F comm,ip,sym 2>/dev/null" | awk -v reads=$R -v hz=999 -f $Q/locks227.awk > $O/locks.txt
	$SSHC "rm -f $D"
	line=$(grep -E "t2-r$n 4k" $G/t2-r$n.log | tail -1)
	say "t2-r$n: $(cpu "$line") | $(head -1 $O/locks.txt)"
done
./settled.sh audit rest 2>&1 | tail -1
say "lock227 all done"
