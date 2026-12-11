#!/bin/bash
# client258.sh <first run>: FLAMEGRAPH round 258, on the client by RPC.
# X: /root/zc-ckern/H258 (H255's source with 2caed5af57fce, a batch's
# pages extracted without a reference; nfs A21E), against I, the stack in
# the client's updates/ (H255; nfs 9092), both with
# nfs.direct_read_batching=1 from /etc/modprobe.d/zc-nfs.conf.
# 1. Integrity on X: verify-rs.sh with fio on libaio (user memory: the
#    batch's pages pinned), then on io_uring with fixedbufs (a bvec: no
#    reference) and odirect250.py after it.  Nothing else unless both
#    pass.
# 2. prof-read.sh, I X X I: READ passes, each with both hosts profiled;
#    the client's CPU a READ and the leaves the change removes
#    (__iov_iter_get_pages_alloc, nfs_direct_read_completion's put).
# 3. The WRITE pass on X.  Then the client back on I.
# IOPS is not run: its 4 KiB READs are one page, never batched (round
# 255's 76583e7beed01), so the change cannot reach them.
set -u
X=/home/serviceadmin/snitm/kernel/linux/NFSD_TCP_WRITE_ZEROCOPY/xeu-rig; cd "$X" || exit 1
. ./common.sh > /dev/null 2>&1
F=$X/../FLAMEGRAPH G=$L/client-258; mkdir -p $G
say() { echo "$(date +%T) $*"; }
H=/root/zc-ckern/H258 V=4CA9C7895BFF9DC6689D3E9 XV=A21E5CA7A2D588FEF129559 IV=90925D138A16333686A136B
NFSM='sunrpc nfsv3 nfsv4 nfs_layout_flexfiles rpcsec_gss_krb5 rpcrdma'
n=${1:?client258.sh <first run number>}
for i in $(seq $n $((n + 4))); do [ -e $L/t2-r$i ] && { say "t2-r$i exists"; exit 1; }; done
csrc() { $SSHC cat /sys/module/nfs/srcversion; }
arm() {	# arm I|X
	case $1 in
	I) [ "$(csrc)" = $IV ] || $SSHC "NFSM='$NFSM' /root/zc-csunrpc/cswap131.sh stock 2>&1 | tail -1" > $G/swap.txt ;;
	X) [ "$(csrc)" = $XV ] || $SSHC "NFSM='$NFSM' /root/zc-csunrpc/cswap131.sh $H/root/ 2>&1 | tail -1" > $G/swap.txt ;;
	esac
	local w=$([ $1 = I ] && echo $IV || echo $XV)
	[ "$(csrc)" = $w ] || { say "the client is not on $1"; return 1; }
	say "arm $1: client nfs $(csrc), direct_read_batching $($SSHC cat /sys/module/nfs/parameters/direct_read_batching)"
}
leaves() {	# the client's leaves for the change
	awk '$4 ~ /^(__iov_iter_get_pages_alloc|nfs_direct_read_completion|iov_iter_extract_pages|unpin_user_pages|__pi_memcpy)$/ {printf "%s %s, ", $4, $1}' $L/t2-r$1/cleaf-all.txt
}
DRB=1 $F/212-client-tx-sock/verify-rs.sh $H $V > $G/verify-libaio.out 2>&1
say "verify on X, libaio: $(grep -E 'verify-rs (PASS|FAIL)' $G/verify-libaio.out | sed 's/^[0-9:]* //'); $(grep 'new kernel warnings' $G/verify-libaio.out | sed 's/^[0-9:]* //')"
DRB=1 ENGINE=io_uring FIO_EXTRA=--fixedbufs=1 CLIENT_CHECK=$F/250-nfs-page-batch/odirect250.py \
	$F/212-client-tx-sock/verify-rs.sh $H $V > $G/verify-uring.out 2>&1
say "verify on X, io_uring fixedbufs: $(grep -E 'verify-rs (PASS|FAIL)' $G/verify-uring.out | sed 's/^[0-9:]* //'); $(grep -h 'odirect250' $G/verify-uring.out | sed 's/^[0-9:]* //'); $(grep 'new kernel warnings' $G/verify-uring.out | sed 's/^[0-9:]* //')"
grep -q 'verify-rs PASS' $G/verify-libaio.out && grep -q 'verify-rs PASS' $G/verify-uring.out ||
	{ say "integrity failed: no A/B"; arm I; exit 1; }
for a in I X X I; do
	arm $a || break
	./prof-read.sh $n "round 258 $a" > $G/t2-r$n.prof 2>&1
	say "$a $(grep "t2-r$n:" $G/t2-r$n.prof | sed 's/^[0-9:]* //')"
	say "$a $(grep ' client:' $G/t2-r$n.prof | sed 's/^[0-9:]* //')"
	say "$a server: $(grep ' server:' $G/t2-r$n.prof | sed 's/^[0-9:]* server: //' | cut -c1-120)"
	say "$a leaves: $(leaves $n)"
	n=$((n + 1))
done
arm X && ./write-check.sh $n > $G/t2-r$n.log 2>&1
say "X WRITE $(grep -i 'write check' $G/t2-r$n.log | tail -1 | sed 's/.*write check: //')"
arm I
./settled.sh audit rest 2>&1 | tail -1
say "client258 all done (client back on I)"
