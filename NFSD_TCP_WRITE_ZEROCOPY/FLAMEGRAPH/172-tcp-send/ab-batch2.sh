#!/bin/bash
# ab-batch2.sh: FLAMEGRAPH round 172, a second B/X set (Mike, 20 November:
# "yes, run a second B/X set after the passes").  On the stack ab-batch.sh
# swapped in (sunrpc A7A7FCD04C94BE4314C888B), no swap: X B X B X B, the
# first set's order reversed, each one nfs4k.sh at iodepth 96 under
# settled-iops.sh, t2-r1295 to r1300.  B is sunrpc.svc_rtc_send_batch_ab
# N, X is Y; the switch is left at Y.
cd /home/serviceadmin/snitm/kernel/linux/NFSD_TCP_WRITE_ZEROCOPY/xeu-rig || exit 1
. ./common.sh > /dev/null 2>&1
PRM=/sys/module/sunrpc/parameters/svc_rtc_send_batch_ab
say() { echo "$(date +%T) $*"; }
for n in $(seq 1295 1300); do [ -e $L/t2-r$n ] && { say "t2-r$n exists"; exit 1; }; done
[ "$(cat /sys/module/sunrpc/srcversion)" = A7A7FCD04C94BE4314C888B ] && [ -e $PRM ] || { say "not on the A/B stack"; exit 1; }
say "$(./settled.sh audit rest 2>&1 | tail -1)"
for x in 1295:X 1296:B 1297:X 1298:B 1299:X 1300:B; do
	n=${x%:*}; a=${x#*:}
	case $a in B) echo N > $PRM ;; X) echo Y > $PRM ;; esac
	say "t2-r$n arm $a: svc_rtc_send_batch_ab $(cat $PRM)"
	line=$(./settled-iops.sh run ../FLAMEGRAPH/108-4k-randread/nfs4k.sh $n:96 2>&1 | grep -E "t2-r$n 4k" | tail -1)
	echo "$line" | cut -d' ' -f2- | sed 's/ | files[^|]*//'
	echo "$line" | awk -v n=$n '{ for (i = 1; i <= NF; i++) { if ($i == "IOPS") m = $(i - 2); if ($i == "busy") { k++; if (k == 1) s = $(i + 1); if (k == 2) c = $(i + 1) } } sub("%", "", s); sub("%", "", c); printf "t2-r%s: server %.2f us, client %.2f us of CPU a READ\n", n, s / 100 * 64 / m, c / 100 * 48 / m }'
done
echo Y > $PRM
say "after: svc_rtc_send_batch_ab $(cat $PRM); $(./settled.sh audit rest 2>&1 | tail -1)"
say "ab-batch2 all done"
