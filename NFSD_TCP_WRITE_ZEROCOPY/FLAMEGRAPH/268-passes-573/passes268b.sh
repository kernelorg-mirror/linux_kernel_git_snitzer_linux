#!/bin/bash
# passes268b.sh <first run>: FLAMEGRAPH round 268, second part: an IOPS
# pass, then another READ pass (Mike, 11 December: "now run an IOPS pass
# and then another READ pass").  The IOPS pass is round 266's:
# settled-iops.sh with round 108's nfs4k.sh at iodepth 96.  The READ pass
# runs once more on RERUN.  Logs go to $L (/dev/shm/zc-run-logs: the root
# drive is failing) and are copied to the client's
# /var/tmp/tardis2-runlogs as each pass ends.
set -u
X=/home/serviceadmin/snitm/kernel/linux/NFSD_TCP_WRITE_ZEROCOPY/xeu-rig; cd "$X" || exit 1
export L=${L:-/dev/shm/zc-run-logs}
. ./common.sh > /dev/null 2>&1
G=$L/passes-268; mkdir -p $G
say() { echo "$(date +%T) $*"; }
keep() { tar -C $L -cf - "$@" | $SSHC "mkdir -p /var/tmp/tardis2-runlogs && tar -C /var/tmp/tardis2-runlogs -xf -"; }
n=${1:?first run}
for i in $(seq $n $((n + 2))); do [ -e $L/t2-r$i ] && { say "t2-r$i exists"; exit 1; }; done
./settled-iops.sh run ../FLAMEGRAPH/108-4k-randread/nfs4k.sh $n:96 > $G/iops-$n.log 2>&1
say "IOPS $(grep -E "t2-r$n 4k" $G/iops-$n.log | tail -1 | sed 's/^[0-9:]* //' | cut -c1-230)"
keep t2-r$n passes-268 settled-iops-after.txt r108-nfs4k-after.txt || say "copy of t2-r$n to the client failed"
n=$((n + 1))
for try in 1 2; do
	./read-check.sh $n > $G/read-$n.log 2>&1
	r=$(grep -E 'PASS|RERUN|FAIL' $G/read-$n.log | tail -1)
	say "read pass t2-r$n: $(echo "$r" | sed 's/^[0-9:]* //' | cut -c1-200)"
	keep t2-r$n passes-268 || say "copy of t2-r$n to the client failed"
	n=$((n + 1))
	[[ "$r" == *RERUN* ]] || break
done
say "passes268b all done; $(./settled.sh audit rest 2>&1 | tail -1)"
keep passes-268
