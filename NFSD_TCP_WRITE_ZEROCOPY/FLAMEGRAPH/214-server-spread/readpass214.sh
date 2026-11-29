#!/bin/bash
# readpass214.sh: FLAMEGRAPH round 214, two more READ passes on the
# client's build 554 (Mike, 29 November: "yes, add two READ passes at
# the end"), to tell whether t2-r1910's 78.83 GB/s (each drive 9.8 to
# 10.0 GB/s, against 10.2 to 10.4 in the 82 GB/s passes of rounds 179 to
# 182) is the low end of the passes' spread or build 554's.  After
# spread214.sh's "all done" line: read-check.sh t2-r1917 and r1918.
cd /home/serviceadmin/snitm/kernel/linux/NFSD_TCP_WRITE_ZEROCOPY/xeu-rig || exit 1
. ./common.sh > /dev/null 2>&1
G=/var/tmp/zc-run-logs/spread-214
say() { echo "$(date +%T) $*"; }
until grep -q "spread214 all done" /var/tmp/zc-run-logs/spread-214.out; do sleep 10; done
for n in 1917 1918; do [ -e $L/t2-r$n ] && { say "t2-r$n exists"; exit 1; }; done
for n in 1917 1918; do
	./step.sh $G rcheck-$n ./read-check.sh $n > $G/t2-r$n.log 2>&1
	say "READ pass: $(grep -E "t2-r$n read check" $G/t2-r$n.log | tail -1)"
	grep -E "^ *(port [ab]|drives of)" $G/t2-r$n.log | sed 's/^ */    /'
done
./settled.sh audit rest 2>&1 | tail -1
say "readpass214 all done"
