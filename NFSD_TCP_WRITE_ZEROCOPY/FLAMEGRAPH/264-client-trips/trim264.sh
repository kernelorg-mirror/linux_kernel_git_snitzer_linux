#!/bin/bash
# trim264.sh <run> <arm B|N>: FLAMEGRAPH round 264, one READ pass with
# the drives trimmed first (Mike, 3 December: "ok, do a TRIM run", after
# the READ passes on H265 (t2-r2216, 76.06) and on H259 (t2-r2217,
# 77.98) both failed with the drives reading 9.6 to 10.0 GB/s each).
# A one-off on Mike's word against AGENTS.md's "No trims": read-check.sh
# TRIM=1 fstrims the eight data drives, rests 120 s, then runs the pass.
# The client is left on B (H259).
set -u
X=/home/serviceadmin/snitm/kernel/linux/NFSD_TCP_WRITE_ZEROCOPY/xeu-rig; cd "$X" || exit 1
. ./common.sh > /dev/null 2>&1
G=$L/client-264; mkdir -p $G
say() { echo "$(date +%T) $*"; }
NFSM='sunrpc nfsv3 nfsv4 nfs_layout_flexfiles rpcsec_gss_krb5 rpcrdma'
BV=1CE3BFC4266B80C46CF1190 NV=9836D769B05FA5F3ED6705B NROOT=/root/zc-ckern/H265/root/
n=${1:?trim264.sh <run> <B|N>} a=${2:?trim264.sh <run> <B|N>}
[ -e $L/t2-r$n ] && { say "t2-r$n exists"; exit 1; }
csrc() { $SSHC cat /sys/module/nfs/srcversion 2>/dev/null; }
arm() {
	local w=$BV; [ $1 = N ] && w=$NV
	if [ "$(csrc)" != $w ]; then
		if [ $1 = N ]; then $SSHC "NFSM='$NFSM' /root/zc-csunrpc/cswap131.sh $NROOT 2>&1 | tail -1" > $G/swap.txt
		else $SSHC "NFSM='$NFSM' /root/zc-csunrpc/cswap131.sh stock 2>&1 | tail -1" > $G/swap.txt; fi
	fi
	[ "$(csrc)" = $w ] || { say "the client is not on $1"; return 1; }
}
arm $a || exit 1
say "trimming the eight data drives, then the READ pass t2-r$n on $a ($(csrc | cut -c1-4))"
TRIM=1 ./read-check.sh $n > $G/read-$n.log 2>&1
f=$L/t2-r$n/run/summary.txt
say "$a ($(csrc | cut -c1-4)) $(grep -E 'PASS|RERUN|FAIL' $G/read-$n.log | tail -1 | sed 's/^[0-9:]* //' | cut -c1-120) | drives $(grep -h 'drives of a' $f | grep -o 'reading [0-9.]* to [0-9.]*'), $(grep -h 'drives of b' $f | grep -o 'reading [0-9.]* to [0-9.]*') | $(grep -h 'client CPUs busy' $f)"
arm B
say "trim264 done; client on B; $(./settled.sh audit rest 2>&1 | tail -1)"
