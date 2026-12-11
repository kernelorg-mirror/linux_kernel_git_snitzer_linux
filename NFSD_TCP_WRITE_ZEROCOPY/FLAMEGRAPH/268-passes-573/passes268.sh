#!/bin/bash
# passes268.sh <first run>: FLAMEGRAPH round 268, one WRITE pass and one
# READ pass on tardis2's build 573 after the boot of 11 December (Mike:
# "yes, run bringup then the WRITE and READ passes").  Each pass once
# more on RERUN.  write-check.sh and read-check.sh run settled.sh apply
# before and after themselves.  Logs go to $L (/dev/shm/zc-run-logs: the
# root drive is failing) and are copied to the client's
# /var/tmp/tardis2-runlogs as each pass ends.
set -u
X=/home/serviceadmin/snitm/kernel/linux/NFSD_TCP_WRITE_ZEROCOPY/xeu-rig; cd "$X" || exit 1
export L=${L:-/dev/shm/zc-run-logs}
. ./common.sh > /dev/null 2>&1
G=$L/passes-268; mkdir -p $G
say() { echo "$(date +%T) $*"; }
keep() { tar -C $L -cf - "$@" | $SSHC "mkdir -p /var/tmp/tardis2-runlogs && tar -C /var/tmp/tardis2-runlogs -xf -"; }
n=${1:?first run}
for i in $(seq $n $((n + 3))); do [ -e $L/t2-r$i ] && { say "t2-r$i exists"; exit 1; }; done
for pass in write read; do
	for try in 1 2; do
		./$pass-check.sh $n > $G/$pass-$n.log 2>&1
		r=$(grep -E 'PASS|RERUN|FAIL' $G/$pass-$n.log | tail -1)
		say "$pass pass t2-r$n: $(echo "$r" | sed 's/^[0-9:]* //' | cut -c1-200)"
		keep t2-r$n passes-268 || say "copy of t2-r$n to the client failed"
		n=$((n + 1))
		[[ "$r" == *RERUN* ]] || break
	done
done
say "passes268 all done; $(./settled.sh audit rest 2>&1 | tail -1)"
keep passes-268 bringup-1211.log
