#!/bin/bash
# ab249.sh <first run>: FLAMEGRAPH round 249, round 212's non-temporal
# reply copy revived at 256 KiB with a size threshold (Mike, 2
# December: "yes, revive 212's NT copy at 256 KiB with a size
# threshold").  The client's stack H (/root/zc-ckern/H249: 559's own
# with 3f4fad39851d7, ->read_sock; 2fedbd1dfca44 and 50eace2fb506e, the
# non-temporal copy and its clip; 5c8076a33bd91, the threshold
# sunrpc.xs_tcp_nt_copy_min, 64 KiB by default; sunrpc B86B).
#
# 1. Integrity: round 212's verify-rs.sh on H at the default threshold,
#    then at 1 (every reply's pages non-temporal, 4 KiB too).  Nothing
#    else runs unless both pass.
# 2. READ passes through prof-read.sh, S N R R N S: S the client's own
#    sunrpc (559, 85BF), N H at 64 KiB, R H at 0 (->read_sock, the
#    copy through the cache).
# 3. IOPS (settled-iops.sh, nfs4k.sh at iodepth 96): S N N S.  4 KiB
#    replies are below the threshold, so this is ->read_sock's cost.
# 4. The WRITE pass on N.  The client is left on N (not persistent: a
#    boot loads 559's own).
set -u
X=/home/serviceadmin/snitm/kernel/linux/NFSD_TCP_WRITE_ZEROCOPY/xeu-rig; cd "$X" || exit 1
. ./common.sh > /dev/null 2>&1
F=$X/../FLAMEGRAPH G=$L/ab-249; mkdir -p $G
say() { echo "$(date +%T) $*"; }
H=/root/zc-ckern/H249 V=B86B9534041D99204CDE6AA
NFSM='sunrpc nfsv3 nfsv4 nfs_layout_flexfiles rpcsec_gss_krb5 rpcrdma'
n=${1:?ab249.sh <first run number>}
for i in $(seq $n $((n + 10))); do [ -e $L/t2-r$i ] && { say "t2-r$i exists"; exit 1; }; done
csrc() { $SSHC cat /sys/module/sunrpc/srcversion; }
arm() {	# arm S|N|R
	case $1 in
	S) [ "$(csrc)" = $V ] && $SSHC "NFSM='$NFSM' /root/zc-csunrpc/cswap131.sh stock 2>&1 | tail -1" > $G/swap.txt ;;
	*) [ "$(csrc)" = $V ] || $SSHC "NFSM='$NFSM' /root/zc-csunrpc/cswap131.sh $H/root/ 2>&1 | tail -1" > $G/swap.txt
	   [ "$(csrc)" = $V ] || { say "the client is not on H"; return 1; }
	   $SSHC "echo $([ $1 = N ] && echo 65536 || echo 0) > /sys/module/sunrpc/parameters/xs_tcp_nt_copy_min" ;;
	esac
	local m=-; [ "$(csrc)" = $V ] && m=$($SSHC cat /sys/module/sunrpc/parameters/xs_tcp_nt_copy_min)
	say "arm $1: client sunrpc $(csrc), xs_tcp_nt_copy_min $m"
}
for t in 65536 1; do
	NT_MIN=$t $F/212-client-tx-sock/verify-rs.sh $H $V > $G/verify-$t.out 2>&1
	say "verify at xs_tcp_nt_copy_min $t: $(grep -E 'verify-rs (PASS|FAIL)' $G/verify-$t.out); $(grep 'new kernel warnings' $G/verify-$t.out | sed 's/^[0-9:]* //')"
	grep -q 'verify-rs PASS' $G/verify-$t.out || { say "integrity failed: no A/B"; arm S; exit 1; }
done
for a in S N R R N S; do
	arm $a || break
	./prof-read.sh $n "client $a" > $G/t2-r$n.out 2>&1
	say "$a READ $(grep -E '^[0-9:]+ t2-r' $G/t2-r$n.out | sed 's/^[0-9:]* //')"
	say "  $a $(grep -E 'client:' $G/t2-r$n.out | sed 's/^[0-9:]* //')"
	say "  $a memcpy, __memcpy_flushcache, _raw_spin_lock: $(grep -E ' (memcpy|__memcpy_flushcache|_raw_spin_lock)$' $L/t2-r$n/cleaf-all.txt | awk '{printf "%s %s; ", $3, $1}')"
	n=$((n + 1))
done
for a in S N N S; do
	arm $a || break
	./settled-iops.sh run ../FLAMEGRAPH/108-4k-randread/nfs4k.sh $n:96 > $G/t2-r$n.log 2>&1
	say "$a IOPS $(grep -E "t2-r$n " $G/t2-r$n.log | tail -1 | cut -d' ' -f2-)"
	n=$((n + 1))
done
arm N && ./write-check.sh $n > $G/t2-r$n.log 2>&1
say "N WRITE $(grep -i 'write check' $G/t2-r$n.log | tail -1 | sed 's/.*write check: //')"
./settled.sh audit rest 2>&1 | tail -1
say "ab249 all done (client left on N)"
