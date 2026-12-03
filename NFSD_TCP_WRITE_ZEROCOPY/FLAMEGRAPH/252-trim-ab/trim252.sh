#!/bin/bash
# trim252.sh <first run>: FLAMEGRAPH round 252, READ passes with and
# without twoport.sh's trim of each drive right before the load (Mike,
# 2 December: "run the trim A/B first").  T: TWO_TRIM=1 (every pass
# until today), N: TWO_TRIM=0.  read-check.sh's own pre-pass trim stays
# off (TRIM=0, round 229).  T N N T T N N T, back to back, each pass's
# rate and each port's drives.
set -u
X=/home/serviceadmin/snitm/kernel/linux/NFSD_TCP_WRITE_ZEROCOPY/xeu-rig; cd "$X" || exit 1
. ./common.sh > /dev/null 2>&1
say() { echo "$(date +%T) $*"; }
n=${1:?trim252.sh <first run number>}
for i in $(seq $n $((n + 7))); do [ -e $L/t2-r$i ] && { say "t2-r$i exists"; exit 1; }; done
for a in T N N T T N N T; do
	t=$([ $a = T ] && echo 1 || echo 0)
	TWO_TRIM=$t ./read-check.sh $n > $L/t2-r$n.trim252 2>&1
	dr=$(grep -h 'drives of' $L/t2-r$n/run/drives.txt 2>/dev/null | sed 's/drives of \(.\) .*reading \([0-9.]* to [0-9.]*\).*/\1 \2/' | paste -sd',')
	say "$a t2-r$n: $(grep -h 'read check' $L/t2-r$n.trim252 | tail -1 | sed 's/.*read check: //') | drives $dr"
	n=$((n + 1))
done
./settled.sh audit rest 2>&1 | tail -1
say "trim252 all done"
