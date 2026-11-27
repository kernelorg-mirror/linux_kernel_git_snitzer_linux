#!/bin/bash
# confirm.sh <n> ...: FLAMEGRAPH round 206, step 4 (Mike, 27 November:
# "run a few more IOPS runs to confirm the new level").  IOPS at the
# settled setting, now RFS off, as every run since round 184
# (settled-iops.sh run nfs4k.sh <n>:96), once a run number, with
# ab-rfs.sh's untraced captures beside each (ab-read.sh reads them).
set -u
X=/home/serviceadmin/snitm/kernel/linux/NFSD_TCP_WRITE_ZEROCOPY/xeu-rig; cd "$X" || exit 1
. ./common.sh > /dev/null 2>&1
H=$(cd ../FLAMEGRAPH/206-rfs-off-iops && pwd)
say() { echo "$(date +%T) $*"; }
[ $# -ge 1 ] || { say "confirm.sh <n> ..."; exit 1; }
for n in "$@"; do [ -e $L/t2-r$n ] && { say "t2-r$n exists"; exit 1; }; done
[ "$(cat /sys/kernel/kexec_crash_loaded)" = 1 ] || { say "kdump not armed"; exit 1; }
[ "$(cat /sys/module/sunrpc/srcversion)" = EF5C4F276ACB7ADF5A4CCA3 ] || { say "sunrpc is not EF5C"; exit 1; }
retrans() { nstat -az TcpRetransSegs | awk '$1 == "TcpRetransSegs" {print $2}'; }
CLI='m() { awk -v t=$1 '\''/^device / {split($2, a, ":"); s = a[1]} $1 == "READ:" && s != "" {print t, s, $2, $5, $6, $7, $8, $9; s = ""}'\'' /proc/self/mountstats; }
m A; for i in 1 2 3 4 5 6 7 8 9 10; do ss -Htn state established "( dport = :2049 )" | awk '\''{split($4, p, ":"); print "S", p[1], $1, $2}'\''; sleep 1; done; m B'
for n in "$@"; do
	s=settled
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
	./settled-iops.sh run ../FLAMEGRAPH/108-4k-randread/nfs4k.sh $n:96 > $O.iops.out 2>&1
	wait
	t1=$(retrans)
	echo $((t1 - t0)) > $O/retrans.txt
	say "t2-r$n $s: $(grep -h 'M IOPS' $O.iops.out | tail -1 | sed 's/ | files.*//; s/^.*: exit/exit/')"
	"$H/ab-read.sh" $O | sed "s/^/$(date +%T) t2-r$n $s /"
done
say "after the runs: $(./settled.sh audit rest 2>&1 | tail -1), rps_sock_flow_entries $(cat /proc/sys/net/core/rps_sock_flow_entries)"
say "confirm all done"
