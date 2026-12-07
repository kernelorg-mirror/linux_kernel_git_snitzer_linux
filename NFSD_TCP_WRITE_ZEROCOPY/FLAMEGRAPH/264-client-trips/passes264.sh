#!/bin/bash
# passes264.sh <first run>: FLAMEGRAPH round 264 (Mike, 4 December: "run
# the READ, WRITE and IOPS passes on H265 from updates/"), with H265
# installed in 106's updates/ (nfs 9836; 4747fc1397a48), loaded by
# cswap131.sh stock: the READ pass (read-check.sh, 81.0, once more on
# RERUN), the WRITE pass (write-check.sh, 77.6, the same), then IOPS
# twice (settled-iops.sh, nfs4k.sh at iodepth 96).
set -u
X=/home/serviceadmin/snitm/kernel/linux/NFSD_TCP_WRITE_ZEROCOPY/xeu-rig; cd "$X" || exit 1
. ./common.sh > /dev/null 2>&1
G=$L/client-264; mkdir -p $G
say() { echo "$(date +%T) $*"; }
n=${1:?passes264.sh <first run number>}
for i in $(seq $n $((n + 5))); do [ -e $L/t2-r$i ] && { say "t2-r$i exists"; exit 1; }; done
v=$($SSHC cat /sys/module/nfs/srcversion 2>/dev/null)
[ "$v" = 9836D769B05FA5F3ED6705B ] || { say "the client is not on H265 (nfs $v)"; exit 1; }
say "client nfs $v from $($SSHC modinfo -n nfs)"
for pass in read write; do
	for try in 1 2; do
		./$pass-check.sh $n > $G/$pass-$n.log 2>&1
		r=$(grep -E 'PASS|RERUN|FAIL' $G/$pass-$n.log | tail -1)
		say "$pass pass t2-r$n: $(echo "$r" | sed 's/^[0-9:]* //' | cut -c1-200)"
		n=$((n + 1))
		[[ "$r" == *RERUN* ]] || break
	done
done
for k in 1 2; do
	./settled-iops.sh run ../FLAMEGRAPH/108-4k-randread/nfs4k.sh $n:96 > $G/t2-r$n.log 2>&1
	say "IOPS $(grep -E "t2-r$n 4k" $G/t2-r$n.log | tail -1 | sed 's/^[0-9:]* //' | cut -c1-230)"
	n=$((n + 1))
done
say "passes264 all done; $(./settled.sh audit rest 2>&1 | tail -1)"
