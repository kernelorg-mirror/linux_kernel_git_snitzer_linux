#!/bin/bash
# ab-copy.sh: FLAMEGRAPH round 166 (b), the READ reply's page kept.  The
# stack from the tip with 84ea4c641133b ("SUNRPC: Keep a reply page that
# only the request holds") and ec2a41be666d1 ("SUNRPC: Copy a small TCP
# reply rather than splicing it"), built with build-svcstack.sh into
# /dev/shm/zc-svcstack-copy and swapped into updates/; the stack it
# replaces is kept in /dev/shm/zc-stack-pre-copy/ first (to go back:
# STACK=/dev/shm/zc-stack-pre-copy SUNRPC_KO=none ./swap-sunrpc.sh).
# Then B (sunrpc.svc_tcp_send_copy_max 0: every reply spliced, as before)
# against C (8192: a 4 KiB READ's reply copied, its pages kept), B C C B,
# each one nfs4k.sh at iodepth 96 under settled-iops.sh, t2-r1260 to
# r1263; then the WRITE and READ passes at C (t2-r1264, r1265): a WRITE's
# reply is small too, so C copies it.
cd /home/serviceadmin/snitm/kernel/linux/NFSD_TCP_WRITE_ZEROCOPY/xeu-rig || exit 1
. ./common.sh > /dev/null 2>&1
G=/var/tmp/zc-run-logs/541; B=/dev/shm/zc-svcstack-copy; K=/dev/shm/zc-stack-pre-copy
U=/lib/modules/$(uname -r)/updates; PRM=/sys/module/sunrpc/parameters/svc_tcp_send_copy_max
say() { echo "$(date +%T) $*"; }
for n in $(seq 1260 1265); do [ -e $L/t2-r$n ] && { say "t2-r$n exists"; exit 1; }; done
[ "$(cat /sys/kernel/kexec_crash_loaded)" = 1 ] || { say "kdump not armed"; exit 1; }
[ "$(ss -Htn state established '( sport = :2049 )' | wc -l)" = 0 ] || { say "NFS connections are up"; exit 1; }
say "tree $(git -C ../.. log --oneline -1 -- net/sunrpc include/linux/sunrpc)"
say "running: sunrpc $(cat /sys/module/sunrpc/srcversion), nfsd $(cat /sys/module/nfsd/srcversion)"
rm -rf $K && mkdir -p $K && (cd $U && cp $(cat .svcstack) $K/) && say "kept: $(ls $K | wc -l) modules in $K"
./step.sh $G swap-copy env STACK=$B/stack SUNRPC_KO=none ./swap-sunrpc.sh > /dev/null 2>&1; tail -6 $G/swap-copy.out | sed 's/^/    /'
say "now: sunrpc $(cat /sys/module/sunrpc/srcversion) (built $(modinfo -F srcversion $B/stack/sunrpc.ko)), nfsd $(cat /sys/module/nfsd/srcversion)"
[ "$(cat /sys/module/sunrpc/srcversion)" = "$(modinfo -F srcversion $B/stack/sunrpc.ko)" ] && [ -e $PRM ] || { say "the new sunrpc is not loaded"; exit 1; }
say "$(./settled.sh apply 2>&1 | tail -1)"
for x in 1260:B 1261:C 1262:C 1263:B; do
	n=${x%:*}; a=${x#*:}
	case $a in B) echo 0 > $PRM ;; C) echo 8192 > $PRM ;; esac
	say "t2-r$n arm $a: svc_tcp_send_copy_max $(cat $PRM)"
	line=$(./settled-iops.sh run ../FLAMEGRAPH/108-4k-randread/nfs4k.sh $n:96 2>&1 | grep -E "t2-r$n 4k" | tail -1)
	echo "$line" | cut -d' ' -f2- | cut -c1-240
	echo "$line" | awk -v n=$n '{ for (i = 1; i <= NF; i++) { if ($i == "IOPS") m = $(i - 2); if ($i == "busy") { k++; if (k == 1) s = $(i + 1); if (k == 2) c = $(i + 1) } } sub("%", "", s); sub("%", "", c); printf "t2-r%s: server %.2f us, client %.2f us of CPU a READ\n", n, s / 100 * 64 / m, c / 100 * 48 / m }'
done
echo 8192 > $PRM
say "the WRITE pass t2-r1264 at copy_max $(cat $PRM): $(./write-check.sh 1264 2>&1 | grep 'write check' | tail -1)"
say "the READ pass t2-r1265 at copy_max $(cat $PRM): $(./read-check.sh 1265 2>&1 | grep 'read check' | tail -1)"
echo 0 > $PRM
say "after: copy_max $(cat $PRM); $(./settled.sh audit rest 2>&1 | tail -1)"
say "ab-copy all done"
