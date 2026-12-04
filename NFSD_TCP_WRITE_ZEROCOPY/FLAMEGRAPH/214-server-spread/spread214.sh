#!/bin/bash
# spread214.sh: FLAMEGRAPH round 214, why the server's CPU a READ is
# 10.9 to 11.0 us in some IOPS runs and 11.7 in others (round 213;
# Mike, 29 November: "start round 214 with the server comparison").
# First the WRITE and READ passes on the client's build 554, now settled
# (t2-r1909, r1910).  Then six runs of round 160's profile.sh (each a
# settled-iops.sh run of nfs4k.sh at iodepth 96, 8 s of perf record on
# the server from the load's eighth second; t2-r1911 to r1916), and in
# each, from the load's eighteenth second, 1 s of conn.bt: each
# connection's receive and send CPUs, into $L/t2-r<n>/conn.txt.  Every
# run profiled the same way, so they compare with each other, not with
# round 213's unprofiled runs.
cd /home/serviceadmin/snitm/kernel/linux/NFSD_TCP_WRITE_ZEROCOPY/xeu-rig || exit 1
. ./common.sh > /dev/null 2>&1
P=../FLAMEGRAPH/214-server-spread; G=/var/tmp/zc-run-logs/spread-214; mkdir -p $G
say() { echo "$(date +%T) $*"; }
for n in $(seq 1909 1916); do [ -e $L/t2-r$n ] && { say "t2-r$n exists"; exit 1; }; done
say "server $(uname -r) sunrpc $(cat /sys/module/sunrpc/srcversion) nfsd $(cat /sys/module/nfsd/srcversion); client $($SSHC 'echo $(uname -r) sunrpc $(cat /sys/module/sunrpc/srcversion)')"
./step.sh $G wcheck-1909 ./write-check.sh 1909 > $G/t2-r1909.log 2>&1
say "WRITE pass: $(grep -E 't2-r1909|PASS|FAIL|RERUN' $G/t2-r1909.log | tail -2 | tr '\n' ' ')"
./step.sh $G rcheck-1910 ./read-check.sh 1910 > $G/t2-r1910.log 2>&1
say "READ pass: $(grep -E 't2-r1910|PASS|FAIL|RERUN' $G/t2-r1910.log | tail -2 | tr '\n' ' ')"
cpu() { echo "$1" | awk -v n=$2 '{ for (i = 1; i <= NF; i++) { if ($i == "IOPS") m = $(i - 2); if ($i == "busy") { k++; if (k == 1) s = $(i + 1); if (k == 2) c = $(i + 1) } } sub("%", "", s); sub("%", "", c); printf "t2-r%s: server %.2f us, client %.2f us of CPU a READ\n", n, s / 100 * 64 / m, c / 100 * 48 / m }'; }
for n in $(seq 1911 1916); do
	O=$L/t2-r$n
	(
		for i in $(seq 1500); do W=$O/run/wire-sec.tsv; [ -f $W ] && [ $(wc -l < $W) -ge 18 ] && break; sleep 0.2; done
		bpftrace -q $P/conn.bt > $G/conn-$n.txt 2>&1
	) &
	bp=$!
	./step.sh $G prof-$n ../FLAMEGRAPH/160-read-cost/profile.sh $n > $G/t2-r$n.log 2>&1
	wait $bp
	cp $G/conn-$n.txt $O/conn.txt
	line=$(grep -E "t2-r$n " $G/t2-r$n.log | tail -1); say "$(echo "$line" | cut -d' ' -f2-)"; cpu "$line" $n
	say "t2-r$n: $(head -1 $O/stages.txt)"
done
./settled.sh audit rest 2>&1 | tail -1
say "spread214 all done"
