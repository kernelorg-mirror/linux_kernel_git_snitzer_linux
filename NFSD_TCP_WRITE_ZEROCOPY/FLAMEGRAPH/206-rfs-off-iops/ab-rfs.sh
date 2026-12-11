#!/bin/bash
# ab-rfs.sh: FLAMEGRAPH round 206 (Mike, 27 November: "please run the
# RFS-off A/B for IOPS").  Round 204 found nfsd's 48 work CPUs full, 13
# to 14% of each in NET_RX that RFS steers there (with an IPI a frame
# from the ring CPUs), while the 16 ring CPUs are 12 to 14% busy.  RFS
# off (EXP_RFS=0: no flow table, no RPS) leaves TCP's receive on the
# ring CPUs.  IOPS runs as every one since round 184 (settled-iops.sh
# run nfs4k.sh <n>:96), in turns: A, RFS 32768 as settled (t2-r1763,
# r1765); B, RFS off (t2-r1764, r1766).  settled.sh apply without
# EXP_RFS puts RFS back after each B run and on any exit
# (settled-iops.sh's own apply keeps EXP_RFS).  Untraced, beside each:
# the client's mountstats (READs a second, queue, rtt) and each socket's
# Recv-Q and Send-Q on both hosts over the load's seconds 5 to 15 (round
# 203), /proc/interrupts and /proc/softirqs at their ends (round 204),
# the flow table during the load, and the server's retransmits.
set -u
X=/home/serviceadmin/snitm/kernel/linux/NFSD_TCP_WRITE_ZEROCOPY/xeu-rig; cd "$X" || exit 1
. ./common.sh > /dev/null 2>&1
H=$(cd ../FLAMEGRAPH/206-rfs-off-iops && pwd)
say() { echo "$(date +%T) $*"; }
for n in 1763 1764 1765 1766; do [ -e $L/t2-r$n ] && { say "t2-r$n exists"; exit 1; }; done
[ "$(cat /sys/kernel/kexec_crash_loaded)" = 1 ] || { say "kdump not armed"; exit 1; }
[ "$(cat /sys/module/sunrpc/srcversion)" = EF5C4F276ACB7ADF5A4CCA3 ] || { say "sunrpc is not EF5C"; exit 1; }
trap 'env -u EXP_RFS ./settled.sh apply > /dev/null 2>&1; say "on exit: $(./settled.sh audit rest 2>&1 | tail -1), rps_sock_flow_entries $(cat /proc/sys/net/core/rps_sock_flow_entries)"' EXIT
retrans() { nstat -az TcpRetransSegs | awk '$1 == "TcpRetransSegs" {print $2}'; }
CLI='m() { awk -v t=$1 '\''/^device / {split($2, a, ":"); s = a[1]} $1 == "READ:" && s != "" {print t, s, $2, $5, $6, $7, $8, $9; s = ""}'\'' /proc/self/mountstats; }
m A; for i in 1 2 3 4 5 6 7 8 9 10; do ss -Htn state established "( dport = :2049 )" | awk '\''{split($4, p, ":"); print "S", p[1], $1, $2}'\''; sleep 1; done; m B'
for r in 1763:A 1764:B 1765:A 1766:B; do
	IFS=: read -r n s <<< "$r"
	O=$L/t2-r$n
	[ "$(ss -Htn state established '( sport = :2049 )' | wc -l)" = 0 ] || { say "a client is connected"; exit 1; }
	./settled.sh audit rest 2>&1 | tail -1 | grep -q 'the settled setting' || { say "not settled"; exit 1; }
	say "t2-r$n $s: start"
	(
		W=$O/run/wire-sec.tsv
		for i in $(seq 3000); do [ -f $W ] && [ $(wc -l < $W) -ge 6 ] && break; sleep 0.2; done
		$SSHC "$CLI" > $O/cli-stages.txt 2>&1 &
		cat /proc/interrupts > $O/irq-0.txt; cat /proc/softirqs > $O/sirq-0.txt
		cat /proc/sys/net/core/rps_sock_flow_entries > $O/rfs-during.txt
		for i in 1 2 3 4 5 6 7 8 9 10; do ss -Htn state established '( sport = :2049 )' | awk '{split($3, p, ":"); print p[1], $1, $2}'; sleep 1; done > $O/srv-ss.txt
		cat /proc/interrupts > $O/irq-1.txt; cat /proc/softirqs > $O/sirq-1.txt
		wait
	) &
	t0=$(retrans)
	if [ $s = B ]; then
		EXP_RFS=0 ./settled-iops.sh run ../FLAMEGRAPH/108-4k-randread/nfs4k.sh $n:96 > $O.iops.out 2>&1
	else
		./settled-iops.sh run ../FLAMEGRAPH/108-4k-randread/nfs4k.sh $n:96 > $O.iops.out 2>&1
	fi
	wait
	t1=$(retrans)
	echo $((t1 - t0)) > $O/retrans.txt
	[ $s = B ] && env -u EXP_RFS ./settled.sh apply 2>&1 | tail -1 | sed "s/^/$(date +%T) t2-r$n settled again: /"
	say "t2-r$n $s: $(grep -h 'M IOPS' $O.iops.out | tail -1 | sed 's/ | files.*//; s/^.*: exit/exit/')"
	"$H/ab-read.sh" $O | sed "s/^/$(date +%T) t2-r$n $s /"
done
say "ab-rfs all done"
