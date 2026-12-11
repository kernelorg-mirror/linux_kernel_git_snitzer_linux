#!/bin/bash
# passes232.sh <dnf pid>: FLAMEGRAPH round 232, the client on build 559
# (Mike, 1 December: "I've updated the 106 client to latest gitlab build
# which rebases ontop of upstream 7.3-stable kernel v7.3.7, run a WRITE
# pass, READ pass and IOPS pass to verify the client hasn't regressed.
# But wait until the kernel upgrade transaction (via dnf) on tardis2 has
# completed").  Waits for the dnf transaction's PID to exit, checks 2 GB
# free on root, then the WRITE pass, the READ pass (TRIM=0, the default)
# and one IOPS run at settled-iops.sh, each after an audit at rest.
cd /home/serviceadmin/snitm/kernel/linux/NFSD_TCP_WRITE_ZEROCOPY/xeu-rig || exit 1
. ./common.sh > /dev/null 2>&1
G=$L/client-232; mkdir -p $G
say() { echo "$(date +%T) $*"; }
gate() {	# gate <n>
	./settled.sh audit rest > $G/audit-$1.txt 2>&1
	tail -1 $G/audit-$1.txt | grep -q 'the settled setting' || { say "t2-r$1: $(tail -1 $G/audit-$1.txt); stop"; exit 1; }
}
[ -n "$1" ] && while kill -0 $1 2>/dev/null; do sleep 10; done
say "dnf done; root $(df -h / | awk 'NR == 2 {print $4}') free"
[ $(df -k / | awk 'NR == 2 {print $4}') -ge 2000000 ] || { say "under 2 GB free on root; stop"; exit 1; }
n=$(ls -d $L/t2-r[0-9]* 2>/dev/null | sed 's/.*t2-r//' | grep -E '^[0-9]+$' | sort -n | tail -1); n=$((n + 1))
for i in $n $((n + 1)) $((n + 2)); do [ -e $L/t2-r$i ] && { say "t2-r$i exists"; exit 1; }; done
gate $n; ./write-check.sh $n > $G/t2-r$n.log 2>&1
say "WRITE pass t2-r$n: $(grep 'write check' $G/t2-r$n.log | tail -1 | sed 's/.*write check: //')"
n=$((n + 1)); gate $n; ./read-check.sh $n > $G/t2-r$n.log 2>&1
dr=$(grep -h 'drives of' $L/t2-r$n/run/drives.txt 2>/dev/null | sed 's/drives of \(.\) .*reading \([0-9.]* to [0-9.]*\).*/\1 \2/' | paste -sd',')
say "READ pass t2-r$n: $(grep 'read check' $G/t2-r$n.log | tail -1 | sed 's/.*read check: //') | drives $dr"
n=$((n + 1)); gate $n; ./step.sh $G iops-$n ./settled-iops.sh run ../FLAMEGRAPH/108-4k-randread/nfs4k.sh $n:96 > $G/t2-r$n.log 2>&1
say "IOPS t2-r$n: $(grep -E "t2-r$n 4k" $G/t2-r$n.log | tail -1 | sed 's/^[0-9:]* //')"
./settled.sh audit rest 2>&1 | tail -1
say "passes232 all done"
