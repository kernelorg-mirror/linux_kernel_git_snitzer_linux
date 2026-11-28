#!/bin/bash
# ab-clock.sh: FLAMEGRAPH round 211, part 3 (Mike, 28 November: "yes,
# build the clock-based change and A/B it").  B: the client's updates/
# stack (0474c66d0e5fc + ac8e88107b21d, nfs 3CA0F76EBA5CA58A299C280,
# cswap131.sh stock).  K: the same with b15d858f0e062's clock ("NFS: Take the
# attribute generation from the monotonic clock"), /root/zc-ckern/HK, nfs
# 36757E32D3419F98532CEED, the other 16 modules B's.  4 KiB random READs
# at iodepth 96, B K B K (t2-r1877 to r1880), then a client profile on K
# (r1881); the client back on B after, K not installed.
cd /home/serviceadmin/snitm/kernel/linux/NFSD_TCP_WRITE_ZEROCOPY/xeu-rig || exit 1
. ./common.sh > /dev/null 2>&1
G=/var/tmp/zc-run-logs/ab-clock-211; mkdir -p $G
say() { echo "$(date +%T) $*"; }
for n in $(seq 1877 1881); do [ -e $L/t2-r$n ] && { say "t2-r$n exists"; exit 1; }; done
NFSM='sunrpc nfsv3 nfsv4 nfs_layout_flexfiles rpcsec_gss_krb5 rpcrdma'
arm() { case $1 in B) r=stock ;; K) r=/root/zc-ckern/HK/root/ ;; esac
	say "arm $1: $($SSHC "NFSM='$NFSM' /root/zc-csunrpc/cswap131.sh $r 2>&1 | tail -1"); client nfs $($SSHC cat /sys/module/nfs/srcversion)"; }
cpu() { echo "$1" | awk -v n=$2 -v a=$3 '{ for (i = 1; i <= NF; i++) { if ($i == "IOPS") m = $(i - 2); if ($i == "busy") { k++; if (k == 1) s = $(i + 1); if (k == 2) c = $(i + 1) } } sub("%", "", s); sub("%", "", c); printf "t2-r%s arm %s: server %.2f us, client %.2f us of CPU a READ\n", n, a, s / 100 * 64 / m, c / 100 * 48 / m }'; }
for x in 1877:B 1878:K 1879:B 1880:K; do
	n=${x%:*}; a=${x#*:}
	arm $a
	./step.sh $G clock-$n ./settled-iops.sh run ../FLAMEGRAPH/108-4k-randread/nfs4k.sh $n:96 > $G/t2-r$n.log 2>&1
	line=$(grep -E "t2-r$n " $G/t2-r$n.log | tail -1); say "$(echo "$line" | cut -d' ' -f2-)"; cpu "$line" $n $a
done
./step.sh $G clock-prof-1881 ../FLAMEGRAPH/161-client-cost/profile-client.sh 1881 > $G/t2-r1881.log 2>&1
line=$(grep -E "t2-r1881 " $G/t2-r1881.log | tail -1); say "K: the client profile: $(echo "$line" | cut -d' ' -f2-)"; cpu "$line" 1881 K
say "K: fio leaves: $(grep -E 'nfs_fattr_init|nfs_direct_pgio_init|ktime_get|read_tsc' $L/t2-r1881/cleaf-fio.txt 2>/dev/null | tr -s ' ' | tr '\n' ';')"
arm B
./settled.sh audit rest 2>&1 | tail -1
say "ab-clock all done"
