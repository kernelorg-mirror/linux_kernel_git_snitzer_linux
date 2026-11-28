#!/bin/bash
# ab-hdr.sh: FLAMEGRAPH round 208, change 1 (Mike, 28 November: "yes, go
# ahead with change 1").  B: the client's updates/ stack (0474c66d0e5fc,
# nfs 948F5E2841950593C284CCA, cswap131.sh stock).  H: the same with
# 71f5205b7d088 ("NFS: Set a new pgio header's flags without atomic
# operations"), /root/zc-ckern/HF, nfs 3CA0F76EBA5CA58A299C280, the other
# 16 modules B's.  4 KiB random READs at iodepth 96, B H B H B H
# (t2-r1853 to r1858); then on H a client profile (r1859), the WRITE pass
# (r1860) and the READ pass (r1861); the client back on B after.
cd /home/serviceadmin/snitm/kernel/linux/NFSD_TCP_WRITE_ZEROCOPY/xeu-rig || exit 1
. ./common.sh > /dev/null 2>&1
G=/var/tmp/zc-run-logs/ab-hdr-208; mkdir -p $G
say() { echo "$(date +%T) $*"; }
for n in $(seq 1853 1861); do [ -e $L/t2-r$n ] && { say "t2-r$n exists"; exit 1; }; done
NFSM='sunrpc nfsv3 nfsv4 nfs_layout_flexfiles rpcsec_gss_krb5 rpcrdma'
arm() { case $1 in B) r=stock ;; H) r=/root/zc-ckern/HF/root/ ;; esac
	say "arm $1: $($SSHC "NFSM='$NFSM' /root/zc-csunrpc/cswap131.sh $r 2>&1 | tail -1"); client nfs $($SSHC cat /sys/module/nfs/srcversion)"; }
io() {
	./step.sh $G hdr-$1 ./settled-iops.sh run ../FLAMEGRAPH/108-4k-randread/nfs4k.sh $1:96 > $G/t2-r$1.log 2>&1
	line=$(grep -E "t2-r$1 " $G/t2-r$1.log | tail -1)
	say "$(echo "$line" | cut -d' ' -f2-)"
	echo "$line" | awk -v n=$1 -v a=$2 '{ for (i = 1; i <= NF; i++) { if ($i == "IOPS") m = $(i - 2); if ($i == "busy") { k++; if (k == 1) s = $(i + 1); if (k == 2) c = $(i + 1) } } sub("%", "", s); sub("%", "", c); printf "t2-r%s arm %s: server %.2f us, client %.2f us of CPU a READ\n", n, a, s / 100 * 64 / m, c / 100 * 48 / m }'
}
for x in 1853:B 1854:H 1855:B 1856:H 1857:B 1858:H; do
	n=${x%:*}; a=${x#*:}
	arm $a; io $n $a
done
say "H: the client profile t2-r1859: $(../FLAMEGRAPH/161-client-cost/profile-client.sh 1859 > $G/t2-r1859.log 2>&1; grep -E 't2-r1859 ' $G/t2-r1859.log | tail -1 | cut -d' ' -f2-)"
say "H: the WRITE pass t2-r1860: $(./write-check.sh 1860 2>&1 | grep 'write check' | tail -1)"
say "H: the READ pass t2-r1861: $(./read-check.sh 1861 2>&1 | grep 'read check' | tail -1)"
arm B
./settled.sh audit rest 2>&1 | tail -1
say "ab-hdr all done"
