#!/bin/bash
# ab-rs.sh: FLAMEGRAPH round 212, candidate 1 (Mike, 29 November: "yes,
# do 2 first then 1").  B: the client's updates/ stack (0474c66d0e5fc +
# ac8e88107b21d + b15d858f0e062, sunrpc 3CECD056E5F3BA0A42D7359,
# cswap131.sh stock).  R: the same with b171560bd0e01 ("SUNRPC: Receive
# a TCP stream's replies with ->read_sock"), /root/zc-ckern/HR, sunrpc
# F238951205CC4D86160F24B; its data checked first by verify-rs.sh.  4 KiB
# random READs at iodepth 96, B R B R (t2-r1885 to r1888), then a client
# profile on R (r1889); the client back on B after, R not installed.
cd /home/serviceadmin/snitm/kernel/linux/NFSD_TCP_WRITE_ZEROCOPY/xeu-rig || exit 1
. ./common.sh > /dev/null 2>&1
G=/var/tmp/zc-run-logs/ab-rs-212; mkdir -p $G
say() { echo "$(date +%T) $*"; }
for n in $(seq 1885 1889); do [ -e $L/t2-r$n ] && { say "t2-r$n exists"; exit 1; }; done
NFSM='sunrpc nfsv3 nfsv4 nfs_layout_flexfiles rpcsec_gss_krb5 rpcrdma'
arm() { case $1 in B) r=stock ;; R) r=/root/zc-ckern/HR/root/ ;; esac
	say "arm $1: $($SSHC "NFSM='$NFSM' /root/zc-csunrpc/cswap131.sh $r 2>&1 | tail -1"); client sunrpc $($SSHC cat /sys/module/sunrpc/srcversion)"; }
cpu() { echo "$1" | awk -v n=$2 -v a=$3 '{ for (i = 1; i <= NF; i++) { if ($i == "IOPS") m = $(i - 2); if ($i == "busy") { k++; if (k == 1) s = $(i + 1); if (k == 2) c = $(i + 1) } } sub("%", "", s); sub("%", "", c); printf "t2-r%s arm %s: server %.2f us, client %.2f us of CPU a READ\n", n, a, s / 100 * 64 / m, c / 100 * 48 / m }'; }
for x in 1885:B 1886:R 1887:B 1888:R; do
	n=${x%:*}; a=${x#*:}
	arm $a
	./step.sh $G rs-$n ./settled-iops.sh run ../FLAMEGRAPH/108-4k-randread/nfs4k.sh $n:96 > $G/t2-r$n.log 2>&1
	line=$(grep -E "t2-r$n " $G/t2-r$n.log | tail -1); say "$(echo "$line" | cut -d' ' -f2-)"; cpu "$line" $n $a
done
./step.sh $G rs-prof-1889 ../FLAMEGRAPH/161-client-cost/profile-client.sh 1889 > $G/t2-r1889.log 2>&1
line=$(grep -E "t2-r1889 " $G/t2-r1889.log | tail -1); say "R: the client profile: $(echo "$line" | cut -d' ' -f2-)"; cpu "$line" 1889 R
say "R: kworker leaves: $(grep -E 'release_sock|lock_sock|tcp_recvmsg|tcp_read_sock|xs_tcp_recv_actor|skb_copy_datagram|_raw_spin_lock_bh' $L/t2-r1889/cleaf-kworker.txt 2>/dev/null | head -8 | tr -s ' ' | tr '\n' ';')"
arm B
./settled.sh audit rest 2>&1 | tail -1
say "ab-rs all done"
