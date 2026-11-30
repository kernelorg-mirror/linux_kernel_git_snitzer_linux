#!/bin/bash
# notrim229.sh: FLAMEGRAPH round 229, step 3 (Mike, 30 November: "yes, run
# the four TRIM=0 passes").  Four READ passes back to back with TRIM=0, at
# the settled setting otherwise: does the fall from pass to pass seen in
# step 2 go away without the fstrim each pass starts with?
# Each pass's line gives its rate and each port's drives.
cd /home/serviceadmin/snitm/kernel/linux/NFSD_TCP_WRITE_ZEROCOPY/xeu-rig || exit 1
. ./common.sh > /dev/null 2>&1
G=$L/notrim-229; mkdir -p $G
say() { echo "$(date +%T) $*"; }
n=$(ls -d $L/t2-r[0-9]* 2>/dev/null | sed 's/.*t2-r//' | grep -E '^[0-9]+$' | sort -n | tail -1); N0=$((n + 1))
for i in $(seq $N0 $((N0 + 3))); do [ -e $L/t2-r$i ] && { say "t2-r$i exists"; exit 1; }; done
for n in $(seq $N0 $((N0 + 3))); do
	./settled.sh audit rest > $G/audit-$n.txt 2>&1
	tail -1 $G/audit-$n.txt | grep -q 'the settled setting' || { say "t2-r$n: $(tail -1 $G/audit-$n.txt); stop"; exit 1; }
	TRIM=0 ./read-check.sh $n > $G/t2-r$n.log 2>&1
	dr=$(grep -h 'drives of' $L/t2-r$n/run/drives.txt | sed 's/drives of \(.\) .*reading \([0-9.]* to [0-9.]*\).*/\1 \2/' | paste -sd',')
	say "READ pass t2-r$n: $(grep 'read check' $G/t2-r$n.log | tail -1 | sed 's/.*read check: //') | drives $dr"
done
say "notrim229 all done"
