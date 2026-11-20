#!/bin/bash
# ab-batch.sh: FLAMEGRAPH round 172, an rtc drain's replies in one sendmsg
# (Mike, 20 November: "yes, write it and run the A/B").  The stack from
# the tip with f77381d3d4b47 ("SUNRPC: Send an rtc drain's replies in one
# sendmsg"), aa2a02abf7a4e (region pages kept out of a batch, contexts
# released first) and the A/B switch 9a6f06f62a5f8, built with build-svcstack.sh
# into /dev/shm/zc-svcstack-batch and swapped into build 545's updates/,
# empty before (to go back: STACK=none SUNRPC_KO=none ./swap-sunrpc.sh).
# Then B (sunrpc.svc_rtc_send_batch_ab N: each reply its own sendmsg, as
# build 545) against X (Y: one sendmsg a drain pass), B X B X B X, each
# one nfs4k.sh at iodepth 96 under settled-iops.sh, t2-r1286 to r1291;
# then count-sends.sh at X (t2-r1292), and the WRITE and READ passes at X
# (t2-r1293, r1294).  The switch is left at Y, its default.
cd /home/serviceadmin/snitm/kernel/linux/NFSD_TCP_WRITE_ZEROCOPY/xeu-rig || exit 1
. ./common.sh > /dev/null 2>&1
G=/var/tmp/zc-run-logs/545; B=/dev/shm/zc-svcstack-batch
PRM=/sys/module/sunrpc/parameters/svc_rtc_send_batch_ab
say() { echo "$(date +%T) $*"; }
for n in $(seq 1286 1294); do [ -e $L/t2-r$n ] && { say "t2-r$n exists"; exit 1; }; done
[ "$(cat /sys/kernel/kexec_crash_loaded)" = 1 ] || { say "kdump not armed"; exit 1; }
[ "$(ss -Htn state established '( sport = :2049 )' | wc -l)" = 0 ] || { say "NFS connections are up"; exit 1; }
say "tree $(git -C ../.. log --oneline -1 -- net/sunrpc include/linux/sunrpc)"
say "running: sunrpc $(cat /sys/module/sunrpc/srcversion), nfsd $(cat /sys/module/nfsd/srcversion)"
./step.sh $G swap-batch env STACK=$B/stack SUNRPC_KO=none ./swap-sunrpc.sh > /dev/null 2>&1; tail -6 $G/swap-batch.out | sed 's/^/    /'
say "now: sunrpc $(cat /sys/module/sunrpc/srcversion) (built $(modinfo -F srcversion $B/stack/sunrpc.ko)), nfsd $(cat /sys/module/nfsd/srcversion)"
[ "$(cat /sys/module/sunrpc/srcversion)" = "$(modinfo -F srcversion $B/stack/sunrpc.ko)" ] && [ -e $PRM ] || { say "the new sunrpc is not loaded"; exit 1; }
say "$(./settled.sh apply 2>&1 | tail -1)"
for x in 1286:B 1287:X 1288:B 1289:X 1290:B 1291:X; do
	n=${x%:*}; a=${x#*:}
	case $a in B) echo N > $PRM ;; X) echo Y > $PRM ;; esac
	say "t2-r$n arm $a: svc_rtc_send_batch_ab $(cat $PRM)"
	line=$(./settled-iops.sh run ../FLAMEGRAPH/108-4k-randread/nfs4k.sh $n:96 2>&1 | grep -E "t2-r$n 4k" | tail -1)
	echo "$line" | cut -d' ' -f2- | cut -c1-240
	echo "$line" | awk -v n=$n '{ for (i = 1; i <= NF; i++) { if ($i == "IOPS") m = $(i - 2); if ($i == "busy") { k++; if (k == 1) s = $(i + 1); if (k == 2) c = $(i + 1) } } sub("%", "", s); sub("%", "", c); printf "t2-r%s: server %.2f us, client %.2f us of CPU a READ\n", n, s / 100 * 64 / m, c / 100 * 48 / m }'
done
echo Y > $PRM
say "t2-r1292 sends counted at $(cat $PRM)"
../FLAMEGRAPH/172-tcp-send/count-sends.sh 1292 > $G/t2-r1292.count.log 2>&1
grep -E "t2-r1292 4k" $G/t2-r1292.count.log | tail -1 | cut -d' ' -f2- | cut -c1-200
grep -E '^reads|^@(send|xmit|split|drv_xmit|write_xmit):' $G/t2-r1292.count.log
say "the WRITE pass t2-r1293 at $(cat $PRM): $(./write-check.sh 1293 2>&1 | grep 'write check' | tail -1)"
say "the READ pass t2-r1294 at $(cat $PRM): $(./read-check.sh 1294 2>&1 | grep 'read check' | tail -1)"
say "after: svc_rtc_send_batch_ab $(cat $PRM); $(./settled.sh audit rest 2>&1 | tail -1)"
say "ab-batch all done"
