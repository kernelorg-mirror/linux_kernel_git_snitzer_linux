#!/bin/bash
# ab264.sh <first run>: FLAMEGRAPH round 264, before its step 1: is the
# client's H259 slower at IOPS than H255?  (Mike, 3 December: "yikes,
# still low.. we were solidly over 4.5".)  Unprofiled IOPS runs
# (settled-iops.sh, nfs4k.sh at iodepth 96), interleaved: A H255
# (/root/zc-ckern/H255/root, nfs 9092, round 255's 4.55 and 4.50 M), B
# H259 (the client's updates/, nfs 1CE3), A B B A.  Waits for
# t2-r2196 (round 263's last unprofiled run) to end first.  The client
# is left on its updates/ (H259).
set -u
X=/home/serviceadmin/snitm/kernel/linux/NFSD_TCP_WRITE_ZEROCOPY/xeu-rig; cd "$X" || exit 1
. ./common.sh > /dev/null 2>&1
G=$L/ab-264; mkdir -p $G
say() { echo "$(date +%T) $*"; }
NFSM='sunrpc nfsv3 nfsv4 nfs_layout_flexfiles rpcsec_gss_krb5 rpcrdma'
AV=90925D138A16333686A136B BV=1CE3BFC4266B80C46CF1190
n=${1:?ab264.sh <first run number>}
until grep -qE 't2-r2196 4k|FAIL|failed' $L/iops263-2196.log 2>/dev/null; do sleep 5; done
for i in $(seq $n $((n + 3))); do [ -e $L/t2-r$i ] && { say "t2-r$i exists"; exit 1; }; done
csrc() { $SSHC cat /sys/module/nfs/srcversion; }
arm() {	# arm A|B
	if [ $1 = A ]; then
		[ "$(csrc)" = $AV ] || $SSHC "NFSM='$NFSM' /root/zc-csunrpc/cswap131.sh /root/zc-ckern/H255/root/ 2>&1 | tail -1" > $G/swap.txt
	else
		[ "$(csrc)" = $BV ] || $SSHC "NFSM='$NFSM' /root/zc-csunrpc/cswap131.sh stock 2>&1 | tail -1" > $G/swap.txt
	fi
	local w=$([ $1 = A ] && echo $AV || echo $BV)
	[ "$(csrc)" = $w ] || { say "the client is not on $1"; return 1; }
	say "arm $1: client nfs $(csrc), direct_read_batching $($SSHC cat /sys/module/nfs/parameters/direct_read_batching)"
}
for a in A B B A; do
	arm $a || break
	# H255's nfs has no direct_write_batching: hold A's audit to that.
	EXP_CLI_MOD=$([ $a = A ] && echo nfs/direct_write_batching=absent) \
		./settled-iops.sh run ../FLAMEGRAPH/108-4k-randread/nfs4k.sh $n:96 > $G/t2-r$n.log 2>&1
	say "$a $(grep -E "t2-r$n 4k" $G/t2-r$n.log | tail -1 | sed 's/^[0-9:]* //' | cut -c1-230)"
	n=$((n + 1))
done
arm B
say "ab264 all done; $(./settled.sh audit rest 2>&1 | tail -1)"
