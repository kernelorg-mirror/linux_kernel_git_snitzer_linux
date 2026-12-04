#!/bin/bash
# readab264b.sh <first run>: FLAMEGRAPH round 264 (Mike, 4 December:
# "run the interleaved READ A/B, H265 first"), after t2-r2235 on H259
# read 83.69 against H265's 80.94, 80.78 and 79.52 that day.  Eight
# READ passes (read-check.sh), N B N B N B N B, back to back:
#   N  H265, the client's updates/ (nfs 9836), cswap131.sh stock
#   B  H259, /root/zc-ckern/H259/root/ (nfs 1CE3)
# Each pass's rate, its drives and the client's load.  The client is
# left on N (its updates/).
set -u
X=/home/serviceadmin/snitm/kernel/linux/NFSD_TCP_WRITE_ZEROCOPY/xeu-rig; cd "$X" || exit 1
. ./common.sh > /dev/null 2>&1
G=$L/client-264; mkdir -p $G
say() { echo "$(date +%T) $*"; }
NFSM='sunrpc nfsv3 nfsv4 nfs_layout_flexfiles rpcsec_gss_krb5 rpcrdma'
NV=9836D769B05FA5F3ED6705B BV=1CE3BFC4266B80C46CF1190 BROOT=/root/zc-ckern/H259/root/
n=${1:?readab264b.sh <first run number>}
for i in $(seq $n $((n + 7))); do [ -e $L/t2-r$i ] && { say "t2-r$i exists"; exit 1; }; done
csrc() { $SSHC cat /sys/module/nfs/srcversion 2>/dev/null; }
arm() {
	local w=$NV r=stock; [ $1 = B ] && { w=$BV; r=$BROOT; }
	[ "$(csrc)" = $w ] || $SSHC "NFSM='$NFSM' /root/zc-csunrpc/cswap131.sh $r 2>&1 | tail -1" > $G/swap.txt
	[ "$(csrc)" = $w ] || { say "the client is not on $1: $(cat $G/swap.txt)"; return 1; }
}
for a in N B N B N B N B; do
	arm $a || break
	./read-check.sh $n > $G/read-$n.log 2>&1
	f=$L/t2-r$n/run/summary.txt
	say "$a ($(csrc | cut -c1-4)) $(grep -E 'PASS|RERUN|FAIL' $G/read-$n.log | tail -1 | sed 's/^[0-9:]* //' | cut -c1-90) | drives $(grep -h 'drives of' $f | grep -o 'reading [0-9.]* to [0-9.]*' | paste -sd' ') | $(grep -h 'client CPUs busy' $f)"
	n=$((n + 1))
done
arm N
say "readab264b all done; client on N ($(csrc | cut -c1-4)); $(./settled.sh audit rest 2>&1 | tail -1)"
