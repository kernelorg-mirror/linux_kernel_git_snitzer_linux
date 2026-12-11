#!/bin/bash
# passes266.sh <first run>: FLAMEGRAPH round 266, the WRITE, READ and
# IOPS passes at the settled setting with svc_reply_tx_volatile Y on
# tardis2 (Mike, 10 December: "yes, run the WRITE, READ and IOPS passes
# at Y").  Each pass once more on RERUN; it stops if the switch is not Y.
set -u
X=/home/serviceadmin/snitm/kernel/linux/NFSD_TCP_WRITE_ZEROCOPY/xeu-rig; cd "$X" || exit 1
. ./common.sh > /dev/null 2>&1
G=$L/passes-266; mkdir -p $G
say() { echo "$(date +%T) $*"; }
n=${1:?first run}
[ "$(cat /sys/module/sunrpc/parameters/svc_reply_tx_volatile)" = Y ] || { say "svc_reply_tx_volatile is not Y"; exit 1; }
./settled.sh audit rest 2>&1 | tail -1 | grep -q 'the settled setting' || { say "not settled"; exit 1; }
for i in $(seq $n $((n + 4))); do [ -e $L/t2-r$i ] && { say "t2-r$i exists"; exit 1; }; done
for pass in write read; do
	for try in 1 2; do
		./$pass-check.sh $n > $G/$pass-$n.log 2>&1
		r=$(grep -E 'PASS|RERUN|FAIL' $G/$pass-$n.log | tail -1)
		say "$pass pass t2-r$n: $(echo "$r" | sed 's/^[0-9:]* //' | cut -c1-200)"
		n=$((n + 1))
		[[ "$r" == *RERUN* ]] || break
	done
done
./settled-iops.sh run ../FLAMEGRAPH/108-4k-randread/nfs4k.sh $n:96 > $G/t2-r$n.log 2>&1
say "IOPS $(grep -E "t2-r$n 4k" $G/t2-r$n.log | tail -1 | sed 's/^[0-9:]* //' | cut -c1-230)"
say "passes266 all done; $(./settled.sh audit rest 2>&1 | tail -1)"
