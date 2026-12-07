#!/bin/bash
# readab264.sh <first run>: FLAMEGRAPH round 264, after t2-r2216's READ
# pass on H265 failed at 76.06 GB/s with the drives at 9.6 to 9.7 GB/s
# each, 3 minutes after a WRITE pass: READ passes (read-check.sh), the
# client on H259 (B) and H265 (N) in turns, B N N B.  The client is left
# on B.
set -u
X=/home/serviceadmin/snitm/kernel/linux/NFSD_TCP_WRITE_ZEROCOPY/xeu-rig; cd "$X" || exit 1
. ./common.sh > /dev/null 2>&1
G=$L/client-264; mkdir -p $G
say() { echo "$(date +%T) $*"; }
NFSM='sunrpc nfsv3 nfsv4 nfs_layout_flexfiles rpcsec_gss_krb5 rpcrdma'
BV=1CE3BFC4266B80C46CF1190 NV=9836D769B05FA5F3ED6705B NROOT=/root/zc-ckern/H265/root/
n=${1:?readab264.sh <first run number>}
for i in $(seq $n $((n + 3))); do [ -e $L/t2-r$i ] && { say "t2-r$i exists"; exit 1; }; done
csrc() { $SSHC cat /sys/module/nfs/srcversion 2>/dev/null; }
arm() {
	local w=$BV; [ $1 = N ] && w=$NV
	if [ "$(csrc)" != $w ]; then
		if [ $1 = N ]; then $SSHC "NFSM='$NFSM' /root/zc-csunrpc/cswap131.sh $NROOT 2>&1 | tail -1" > $G/swap.txt
		else $SSHC "NFSM='$NFSM' /root/zc-csunrpc/cswap131.sh stock 2>&1 | tail -1" > $G/swap.txt; fi
	fi
	[ "$(csrc)" = $w ] || { say "the client is not on $1"; return 1; }
}
for a in B N N B; do
	arm $a || break
	./read-check.sh $n > $G/read-$n.log 2>&1
	f=$L/t2-r$n/run/summary.txt
	say "$a ($(csrc | cut -c1-4)) $(grep -E 'PASS|RERUN|FAIL' $G/read-$n.log | tail -1 | sed 's/^[0-9:]* //' | cut -c1-120) | drives $(grep -h 'drives of a' $f | grep -o 'reading [0-9.]* to [0-9.]*'), $(grep -h 'drives of b' $f | grep -o 'reading [0-9.]* to [0-9.]*') | $(grep -h 'client CPUs busy' $f)"
	n=$((n + 1))
done
arm B
say "readab264 all done; $(./settled.sh audit rest 2>&1 | tail -1)"
