#!/bin/bash
# ab249b.sh <first run>: FLAMEGRAPH round 249, ->read_sock alone at
# 256 KiB (Mike, 2 December: "yes, run the read_sock-alone A/B"), after
# the non-temporal copy was dropped.  The client's build H
# (/root/zc-ckern/H249, sunrpc B86B: ->read_sock, the dropped
# non-temporal copy and its threshold) at xs_tcp_nt_copy_min 0 is
# ->read_sock with the copy through the cache, and nothing else.
#
# 1. Integrity: verify-rs.sh on H at 0, the one path of H not checked
#    yet at 256 KiB.
# 2. READ passes through prof-read.sh, S R R S: S the client's own
#    sunrpc (559, 85BF), R H at 0.
# 3. IOPS (settled-iops.sh, nfs4k.sh at iodepth 96), S R R S.
# 4. The WRITE pass on R.  Then the client back on S.
set -u
X=/home/serviceadmin/snitm/kernel/linux/NFSD_TCP_WRITE_ZEROCOPY/xeu-rig; cd "$X" || exit 1
. ./common.sh > /dev/null 2>&1
F=$X/../FLAMEGRAPH G=$L/ab-249b; mkdir -p $G
say() { echo "$(date +%T) $*"; }
H=/root/zc-ckern/H249 V=B86B9534041D99204CDE6AA
NFSM='sunrpc nfsv3 nfsv4 nfs_layout_flexfiles rpcsec_gss_krb5 rpcrdma'
n=${1:?ab249b.sh <first run number>}
for i in $(seq $n $((n + 8))); do [ -e $L/t2-r$i ] && { say "t2-r$i exists"; exit 1; }; done
csrc() { $SSHC cat /sys/module/sunrpc/srcversion; }
arm() {	# arm S|R
	case $1 in
	S) [ "$(csrc)" = $V ] && $SSHC "NFSM='$NFSM' /root/zc-csunrpc/cswap131.sh stock 2>&1 | tail -1" > $G/swap.txt ;;
	R) [ "$(csrc)" = $V ] || $SSHC "NFSM='$NFSM' /root/zc-csunrpc/cswap131.sh $H/root/ 2>&1 | tail -1" > $G/swap.txt
	   [ "$(csrc)" = $V ] || { say "the client is not on H"; return 1; }
	   $SSHC "echo 0 > /sys/module/sunrpc/parameters/xs_tcp_nt_copy_min" ;;
	esac
	local m=-; [ "$(csrc)" = $V ] && m=$($SSHC cat /sys/module/sunrpc/parameters/xs_tcp_nt_copy_min)
	say "arm $1: client sunrpc $(csrc), xs_tcp_nt_copy_min $m"
}
NT_MIN=0 $F/212-client-tx-sock/verify-rs.sh $H $V > $G/verify-0.out 2>&1
say "verify at xs_tcp_nt_copy_min 0: $(grep -E 'verify-rs (PASS|FAIL)' $G/verify-0.out | sed 's/^[0-9:]* //'); $(grep 'new kernel warnings' $G/verify-0.out | sed 's/^[0-9:]* //')"
grep -q 'verify-rs PASS' $G/verify-0.out || { say "integrity failed: no A/B"; arm S; exit 1; }
for a in S R R S; do
	arm $a || break
	./prof-read.sh $n "client $a" > $G/t2-r$n.out 2>&1
	say "$a READ $(grep -E '^[0-9:]+ t2-r' $G/t2-r$n.out | sed 's/^[0-9:]* //')"
	say "  $a $(grep -E 'client:' $G/t2-r$n.out | sed 's/^[0-9:]* //')"
	say "  $a client perf stat k cycles a READ $(sed -n 's/.*client \([0-9.]*\) + \([0-9.]*\) = \([0-9.]*\) \/ \([0-9.]*\).*/\4 (staged \1)/p' $L/t2-r$n/cycles-check.txt); memcpy, _raw_spin_lock, lock_sock_nested, [unknown]: $(grep -E ' (memcpy|_raw_spin_lock|lock_sock_nested|\[unknown\])$' $L/t2-r$n/cleaf-all.txt | awk '{printf "%s %s; ", $4, $1}')"
	n=$((n + 1))
done
for a in S R R S; do
	arm $a || break
	./settled-iops.sh run ../FLAMEGRAPH/108-4k-randread/nfs4k.sh $n:96 > $G/t2-r$n.log 2>&1
	say "$a IOPS $(grep -E "t2-r$n " $G/t2-r$n.log | tail -1 | cut -d' ' -f2-)"
	n=$((n + 1))
done
arm R && ./write-check.sh $n > $G/t2-r$n.log 2>&1
say "R WRITE $(grep -i 'write check' $G/t2-r$n.log | tail -1 | sed 's/.*write check: //')"
arm S
./settled.sh audit rest 2>&1 | tail -1
say "ab249b all done"
