#!/bin/bash
# ab264s.sh <first run>: FLAMEGRAPH round 264, before its step 1: did
# IOPS step down when the client went from 559's own NFS modules (round
# 243's 4.55 to 4.66 M) to stacks built on it with cbuild136.sh (round
# 250 on, 4.35 to 4.61)?  (Mike, 3 December: "ok, do the A/B before
# round 264's trip count".)  Unprofiled IOPS runs (settled-iops.sh,
# nfs4k.sh at iodepth 96), interleaved: S 559's own (the module root
# /root/zc-ckern/R559/root, the rpm's kernel/ tree with no updates/:
# nfs D6C9, sunrpc 85BF; zc-nfs.conf's two batching options are unknown
# to it and ignored), B H259 (the client's updates/, nfs 1CE3), S B B S.
# The client is left on its updates/ (H259).
set -u
X=/home/serviceadmin/snitm/kernel/linux/NFSD_TCP_WRITE_ZEROCOPY/xeu-rig; cd "$X" || exit 1
. ./common.sh > /dev/null 2>&1
G=$L/ab-264s; mkdir -p $G
say() { echo "$(date +%T) $*"; }
NFSM='sunrpc nfsv3 nfsv4 nfs_layout_flexfiles rpcsec_gss_krb5 rpcrdma'
AV=D6C9DC7251D92AF9B01A779 BV=1CE3BFC4266B80C46CF1190
n=${1:?ab264s.sh <first run number>}
for i in $(seq $n $((n + 3))); do [ -e $L/t2-r$i ] && { say "t2-r$i exists"; exit 1; }; done
csrc() { $SSHC cat /sys/module/nfs/srcversion; }
arm() {	# arm A (S, 559's own)|B
	if [ $1 = A ]; then
		[ "$(csrc)" = $AV ] || $SSHC "NFSM='$NFSM' /root/zc-csunrpc/cswap131.sh /root/zc-ckern/R559/root/ 2>&1 | tail -1" > $G/swap.txt
	else
		[ "$(csrc)" = $BV ] || $SSHC "NFSM='$NFSM' /root/zc-csunrpc/cswap131.sh stock 2>&1 | tail -1" > $G/swap.txt
	fi
	local w=$([ $1 = A ] && echo $AV || echo $BV)
	[ "$(csrc)" = $w ] || { say "the client is not on $1"; return 1; }
	say "arm $1: client nfs $(csrc), sunrpc $($SSHC cat /sys/module/sunrpc/srcversion), direct_read_batching $($SSHC cat /sys/module/nfs/parameters/direct_read_batching 2>/dev/null || echo absent)"
}
for a in A B B A; do
	arm $a || break
	# 559's own nfs has neither batching switch: hold S's audit to that.
	EXP_CLI_MOD=$([ $a = A ] && echo "nfs/direct_read_batching=absent nfs/direct_write_batching=absent") \
		./settled-iops.sh run ../FLAMEGRAPH/108-4k-randread/nfs4k.sh $n:96 > $G/t2-r$n.log 2>&1
	say "$a $(grep -E "t2-r$n 4k" $G/t2-r$n.log | tail -1 | sed 's/^[0-9:]* //' | cut -c1-230)"
	n=$((n + 1))
done
arm B
say "ab264s all done; $(./settled.sh audit rest 2>&1 | tail -1)"
