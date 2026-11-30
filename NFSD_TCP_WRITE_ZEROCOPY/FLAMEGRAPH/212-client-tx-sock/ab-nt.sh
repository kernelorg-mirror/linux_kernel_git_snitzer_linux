#!/bin/bash
# ab-nt.sh: FLAMEGRAPH round 212 (Mike, 29 November: "yes, try 1 first
# then 2"; 1, the drain put where it overlaps, has nothing to gain,
# ntstore.c).  2: 8fd042f80ad60 ("SUNRPC: Copy a TCP reply's pages with
# non-temporal stores on x86-64").  First verify-rs.sh on N, then R
# (/root/zc-ckern/HR: the updates/ stack with b171560bd0e01, sunrpc
# F238951205CC4D86160F24B) against N (/root/zc-ckern/HN: R with
# 8fd042f80ad60 and its fix ef517c6196926, sunrpc B2231C62110DCC942DC1FA7;
# the build without the fix took the client down on 29 November, 01:29),
# 4 KiB random READs at
# iodepth 96, R N R N (t2-r1899 to r1902), then a client profile on N
# (r1903); the client back on its updates/ stack after, N not installed.
cd /home/serviceadmin/snitm/kernel/linux/NFSD_TCP_WRITE_ZEROCOPY/xeu-rig || exit 1
. ./common.sh > /dev/null 2>&1
G=/var/tmp/zc-run-logs/ab-nt-212; mkdir -p $G
say() { echo "$(date +%T) $*"; }
for n in $(seq 1899 1903); do [ -e $L/t2-r$n ] && { say "t2-r$n exists"; exit 1; }; done
../FLAMEGRAPH/212-client-tx-sock/verify-rs.sh /root/zc-ckern/HN B2231C62110DCC942DC1FA7 | tee $G-verify.out
grep -q "verify-rs PASS" $G-verify.out || { say "N's data check failed: no A/B"; exit 1; }
NFSM='sunrpc nfsv3 nfsv4 nfs_layout_flexfiles rpcsec_gss_krb5 rpcrdma'
arm() { case $1 in B) r=stock ;; R) r=/root/zc-ckern/HR/root/ ;; N) r=/root/zc-ckern/HN/root/ ;; esac
	say "arm $1: $($SSHC "NFSM='$NFSM' /root/zc-csunrpc/cswap131.sh $r 2>&1 | tail -1"); client sunrpc $($SSHC cat /sys/module/sunrpc/srcversion)"; }
cpu() { echo "$1" | awk -v n=$2 -v a=$3 '{ for (i = 1; i <= NF; i++) { if ($i == "IOPS") m = $(i - 2); if ($i == "busy") { k++; if (k == 1) s = $(i + 1); if (k == 2) c = $(i + 1) } } sub("%", "", s); sub("%", "", c); printf "t2-r%s arm %s: server %.2f us, client %.2f us of CPU a READ\n", n, a, s / 100 * 64 / m, c / 100 * 48 / m }'; }
for x in 1899:R 1900:N 1901:R 1902:N; do
	n=${x%:*}; a=${x#*:}
	arm $a
	./step.sh $G nt-$n ./settled-iops.sh run ../FLAMEGRAPH/108-4k-randread/nfs4k.sh $n:96 > $G/t2-r$n.log 2>&1
	line=$(grep -E "t2-r$n " $G/t2-r$n.log | tail -1); say "$(echo "$line" | cut -d' ' -f2-)"; cpu "$line" $n $a
done
./step.sh $G nt-prof-1903 ../FLAMEGRAPH/161-client-cost/profile-client.sh 1903 > $G/t2-r1903.log 2>&1
line=$(grep -E "t2-r1903 " $G/t2-r1903.log | tail -1); say "N: the client profile: $(echo "$line" | cut -d' ' -f2-)"; cpu "$line" 1903 N
say "N: kworker leaves (kernel's only are named right): $(grep -E ' (_raw_spin_lock|_raw_spin_lock_bh|lock_sock_nested|_copy_to_iter|__skb_datagram_iter|__memcpy_flushcache|skb_seq_read|clean_cache_range)$' $L/t2-r1903/cleaf-kworker.txt 2>/dev/null | head -8 | tr -s ' ' | tr '\n' ';')"
arm B
./settled.sh audit rest 2>&1 | tail -1
say "ab-nt all done"
