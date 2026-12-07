#!/bin/bash
# c3ca0-216.sh: FLAMEGRAPH round 216 (Mike, 29 November: "yes, build
# 3CA0 for 554 after round 215").  The READ pass read 82.41 GB/s
# (t2-r1867) with the client on build 545 and the 3CA0 stack, and 78.83
# to 79.38 on build 554's own modules (t2-r1910, r1917, r1918), the
# server the same.  So: 3CA0's source (/root/zc-ckern/HF: 0474c66d0e5fc
# with ac8e88107b21d) built with cbuild136.sh against build 554 into
# /root/zc-ckern/HF554, loaded from its module root with cswap131.sh
# (not installed: a reboot or "cswap131.sh stock" brings back 554's
# own), its nfs and sunrpc checked to be 3CA0's and 3CEC's.  Then the
# WRITE pass, two READ passes and three IOPS runs of settled-iops.sh at
# iodepth 96, from run N0 on (after round 215's last), and the client
# back on 554's own modules.  Waits first for round 215 to end.
cd /home/serviceadmin/snitm/kernel/linux/NFSD_TCP_WRITE_ZEROCOPY/xeu-rig || exit 1
. ./common.sh > /dev/null 2>&1
say() { echo "$(date +%T) $*"; }
until grep -q 'l2share215 all done' $L/l2share-215.out 2>/dev/null; do sleep 20; done
n=$(ls -d $L/t2-r[0-9]* 2>/dev/null | sed 's/.*t2-r//' | grep -E '^[0-9]+$' | sort -n | tail -1); N0=$((n + 1))
for i in $(seq $N0 $((N0 + 7))); do [ -e $L/t2-r$i ] && { say "t2-r$i exists"; exit 1; }; done
NFSM='sunrpc nfsv3 nfsv4 nfs_layout_flexfiles rpcsec_gss_krb5 rpcrdma'
R=/root/zc-ckern/HF554
say "build on the client ($($SSHC uname -r)) into $R"
$SSHC "set -e; rm -rf $R; mkdir $R; cd /root/zc-ckern/HF; cp -a fs net include COMMIT $R/; find $R \( -name '*.o' -o -name '*.ko' -o -name '.*.cmd' -o -name '*.mod*' -o -name 'Module.symvers' -o -name 'modules.order' \) -delete; /root/zc-ckern/cbuild136.sh $R" 2>&1 | tail -3
nv=$($SSHC "modinfo -F srcversion $R/root/lib/modules/\$(uname -r)/updates/nfs.ko"); sv=$($SSHC "modinfo -F srcversion $R/root/lib/modules/\$(uname -r)/updates/sunrpc.ko")
say "built: nfs $nv sunrpc $sv"
[ "$nv" = 3CA0F76EBA5CA58A299C280 ] && [ "$sv" = 3CECD056E5F3BA0A42D7359 ] || { say "not 3CA0's and 3CEC's source; stop"; exit 1; }
say "arm 3CA0: $($SSHC "NFSM='$NFSM' /root/zc-csunrpc/cswap131.sh $R/root/ 2>&1 | tail -1"); client nfs $($SSHC cat /sys/module/nfs/srcversion)"
[ "$($SSHC cat /sys/module/nfs/srcversion)" = 3CA0F76EBA5CA58A299C280 ] || { say "the client is not on 3CA0"; exit 1; }
cpu() { echo "$1" | awk -v n=$2 '{ for (i = 1; i <= NF; i++) { if ($i == "IOPS") m = $(i - 2); if ($i == "busy") { k++; if (k == 1) s = $(i + 1); if (k == 2) c = $(i + 1) } } sub("%", "", s); sub("%", "", c); printf "t2-r%s: server %.2f us, client %.2f us of CPU a READ\n", n, s / 100 * 64 / m, c / 100 * 48 / m }'; }
n=$N0
G=$L/c3ca0-216
./write-check.sh $n > $G/t2-r$n.log 2>&1; say "WRITE pass t2-r$n: $(grep 'write check' $G/t2-r$n.log | tail -1)"; n=$((n + 1))
for k in 1 2; do
	./read-check.sh $n > $G/t2-r$n.log 2>&1
	say "READ pass t2-r$n: $(grep 'read check' $G/t2-r$n.log | tail -1) | drives $(grep 'drives of' $G/t2-r$n.log | grep -oE 'reading [0-9.]+ to [0-9.]+' | paste -sd' ')"; n=$((n + 1))
done
for k in 1 2 3; do
	./step.sh $G iops-$n ./settled-iops.sh run ../FLAMEGRAPH/108-4k-randread/nfs4k.sh $n:96 > $G/t2-r$n.log 2>&1
	line=$(grep -E "t2-r$n " $G/t2-r$n.log | tail -1); say "$(echo "$line" | cut -d' ' -f2-)"; say "$(cpu "$line" $n)"
	n=$((n + 1))
done
say "back to 554's own: $($SSHC "NFSM='$NFSM' /root/zc-csunrpc/cswap131.sh stock 2>&1 | tail -1"); client nfs $($SSHC cat /sys/module/nfs/srcversion)"
./settled.sh audit rest 2>&1 | tail -1
say "c3ca0-216 all done"
