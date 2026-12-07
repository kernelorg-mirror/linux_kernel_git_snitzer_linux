#!/bin/bash
# ab-rs2.sh: FLAMEGRAPH round 212, candidate 1 with 1da5adfe9811c (Mike,
# 29 November: "yes, do 2 first then 1").  ab-rs.sh found R's socket
# lock saving taken back by queue_lock, a reply looked up again for each
# skb it spans.  First verify-rs.sh on P, then B: the client's updates/
# stack (0474c66d0e5fc + ac8e88107b21d + b15d858f0e062, sunrpc
# 3CECD056E5F3BA0A42D7359, cswap131.sh stock).  P: the same with
# b171560bd0e01 and 1da5adfe9811c ("SUNRPC: Keep a reply's request
# pinned for the rest of a read_sock hold"), /root/zc-ckern/HP, sunrpc
# 8E284BB677DDAC0704EB87E.  4 KiB random READs at iodepth 96, B P B P
# (t2-r1890 to r1893), then a client profile on P (r1894); the client
# back on B after, P not installed.
cd /home/serviceadmin/snitm/kernel/linux/NFSD_TCP_WRITE_ZEROCOPY/xeu-rig || exit 1
. ./common.sh > /dev/null 2>&1
G=/var/tmp/zc-run-logs/ab-rs2-212; mkdir -p $G
say() { echo "$(date +%T) $*"; }
for n in $(seq 1890 1894); do [ -e $L/t2-r$n ] && { say "t2-r$n exists"; exit 1; }; done
../FLAMEGRAPH/212-client-tx-sock/verify-rs.sh /root/zc-ckern/HP 8E284BB677DDAC0704EB87E | tee $G-verify.out
grep -q "verify-rs PASS" $G-verify.out || { say "P's data check failed: no A/B"; exit 1; }
NFSM='sunrpc nfsv3 nfsv4 nfs_layout_flexfiles rpcsec_gss_krb5 rpcrdma'
arm() { case $1 in B) r=stock ;; P) r=/root/zc-ckern/HP/root/ ;; esac
	say "arm $1: $($SSHC "NFSM='$NFSM' /root/zc-csunrpc/cswap131.sh $r 2>&1 | tail -1"); client sunrpc $($SSHC cat /sys/module/sunrpc/srcversion)"; }
cpu() { echo "$1" | awk -v n=$2 -v a=$3 '{ for (i = 1; i <= NF; i++) { if ($i == "IOPS") m = $(i - 2); if ($i == "busy") { k++; if (k == 1) s = $(i + 1); if (k == 2) c = $(i + 1) } } sub("%", "", s); sub("%", "", c); printf "t2-r%s arm %s: server %.2f us, client %.2f us of CPU a READ\n", n, a, s / 100 * 64 / m, c / 100 * 48 / m }'; }
for x in 1890:B 1891:P 1892:B 1893:P; do
	n=${x%:*}; a=${x#*:}
	arm $a
	./step.sh $G rs2-$n ./settled-iops.sh run ../FLAMEGRAPH/108-4k-randread/nfs4k.sh $n:96 > $G/t2-r$n.log 2>&1
	line=$(grep -E "t2-r$n " $G/t2-r$n.log | tail -1); say "$(echo "$line" | cut -d' ' -f2-)"; cpu "$line" $n $a
done
./step.sh $G rs2-prof-1894 ../FLAMEGRAPH/161-client-cost/profile-client.sh 1894 > $G/t2-r1894.log 2>&1
line=$(grep -E "t2-r1894 " $G/t2-r1894.log | tail -1); say "P: the client profile: $(echo "$line" | cut -d' ' -f2-)"; cpu "$line" 1894 P
say "P: kworker leaves: $(grep -E 'release_sock|lock_sock|tcp_recvmsg|tcp_read_sock|xs_tcp_recv_actor|skb_copy_datagram|_raw_spin_lock_bh' $L/t2-r1894/cleaf-kworker.txt 2>/dev/null | head -8 | tr -s ' ' | tr '\n' ';')"
arm B
./settled.sh audit rest 2>&1 | tail -1
say "ab-rs2 all done"
