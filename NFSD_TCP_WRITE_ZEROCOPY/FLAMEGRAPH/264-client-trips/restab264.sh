#!/bin/bash
# restab264.sh <first run>: FLAMEGRAPH round 264 (Mike, 3 December: "let
# the drives rest 2 hours, then run H259 READ pass and then the A/B"),
# after both stacks' READ passes read 76 to 80 GB/s with the drives slow
# since t2-r2215's WRITE pass (and t2-r2219's trim).
# 1. 2 hours with nothing run.
# 2. <n>: a READ pass on H259 (read-check.sh): is the baseline back?
# 3. <n+1> to <n+4>: READ passes N B B N (H265 first, Mike: "switch A/B
#    so it starts with H265"; H259, H265) with both hosts
#    profiled (prof-read.sh, as round 258's client A/B): the rate and the
#    client's CPU a READ by stage.
# The client is left on H259.
set -u
X=/home/serviceadmin/snitm/kernel/linux/NFSD_TCP_WRITE_ZEROCOPY/xeu-rig; cd "$X" || exit 1
. ./common.sh > /dev/null 2>&1
G=$L/client-264; mkdir -p $G
say() { echo "$(date +%T) $*"; }
NFSM='sunrpc nfsv3 nfsv4 nfs_layout_flexfiles rpcsec_gss_krb5 rpcrdma'
BV=1CE3BFC4266B80C46CF1190 NV=9836D769B05FA5F3ED6705B NROOT=/root/zc-ckern/H265/root/
n=${1:?restab264.sh <first run number>}
for i in $(seq $n $((n + 4))); do [ -e $L/t2-r$i ] && { say "t2-r$i exists"; exit 1; }; done
csrc() { $SSHC cat /sys/module/nfs/srcversion 2>/dev/null; }
arm() {
	local w=$BV; [ $1 = N ] && w=$NV
	if [ "$(csrc)" != $w ]; then
		if [ $1 = N ]; then $SSHC "NFSM='$NFSM' /root/zc-csunrpc/cswap131.sh $NROOT 2>&1 | tail -1" > $G/swap.txt
		else $SSHC "NFSM='$NFSM' /root/zc-csunrpc/cswap131.sh stock 2>&1 | tail -1" > $G/swap.txt; fi
	fi
	[ "$(csrc)" = $w ] || { say "the client is not on $1"; return 1; }
}
drives() { local f=$L/t2-r$1/run/summary.txt; echo "drives $(grep -h 'drives of a' $f | grep -o 'reading [0-9.]* to [0-9.]*'), $(grep -h 'drives of b' $f | grep -o 'reading [0-9.]* to [0-9.]*') | $(grep -h 'client CPUs busy' $f)"; }
arm B || exit 1
# RESTAB: seconds of rest left (the 2 hours counted from the first
# start).  Not REST: read-check.sh and twoport.sh read REST for their
# own rest, and the 2 hours leaked into t2-r2224's first start.
say "the drives rest $((${RESTAB:-7200} / 60)) min more"
sleep ${RESTAB:-7200}
./read-check.sh $n > $G/read-$n.log 2>&1
say "B (1CE3) $(grep -E 'PASS|RERUN|FAIL' $G/read-$n.log | tail -1 | sed 's/^[0-9:]* //' | cut -c1-110) | $(drives $n)"
n=$((n + 1))
for a in N B B N; do
	arm $a || break
	./prof-read.sh $n "round 264 $a" > $G/t2-r$n.prof 2>&1
	say "$a ($(csrc | cut -c1-4)) $(grep "t2-r$n:" $G/t2-r$n.prof | sed 's/^[0-9:]* //' | cut -c1-110) | $(drives $n)"
	say "$a $(grep ' client:' $G/t2-r$n.prof | sed 's/^[0-9:]* //' | cut -c1-200)"
	n=$((n + 1))
done
arm B
say "restab264 all done; client on B; $(./settled.sh audit rest 2>&1 | tail -1)"
