#!/bin/bash
# client259.sh <first run>: FLAMEGRAPH round 259, on the client by RPC.
# One build, /root/zc-ckern/H259 (H258's source with 313782f85c03b; nfs
# 1CE3), the switch set at run time: O nfs.direct_write_batching=0, B 1
# (direct_read_batching 1 in both, from zc-nfs.conf).  The client is put
# back on I, its updates/ (H258, nfs A21E), at the end.
# 1. Integrity on B: verify-rs.sh at wsize 64 KiB, so that its 256 KiB
#    writes are four UNSTABLE WRITEs and a COMMIT, on libaio (user
#    memory, pinned) and on io_uring with fixedbufs (a bvec), then
#    odirect259.py (WRITEs at odd offsets, lengths and buffers, at the
#    default wsize) and odirect250.py.  Nothing else unless both pass.
# 2. profwrite259.sh, O B B O: WRITE passes (8 MiB writes on libaio,
#    wsize 256 KiB: 32 UNSTABLE WRITEs and a COMMIT each), the client's
#    CPU a WRITE.
# No READ pass and no IOPS: the change is on the WRITE path only (its
# switch is read in nfs_direct_write_schedule_iovec(), and a READ's
# completion is untouched).
set -u
X=/home/serviceadmin/snitm/kernel/linux/NFSD_TCP_WRITE_ZEROCOPY/xeu-rig; cd "$X" || exit 1
. ./common.sh > /dev/null 2>&1
F=$X/../FLAMEGRAPH R=$F/259-write-batch G=$L/client-259; mkdir -p $G
say() { echo "$(date +%T) $*"; }
H=/root/zc-ckern/H259 V=4CA9C7895BFF9DC6689D3E9 WV=1CE3BFC4266B80C46CF1190 IV=A21E5CA7A2D588FEF129559
NFSM='sunrpc nfsv3 nfsv4 nfs_layout_flexfiles rpcsec_gss_krb5 rpcrdma'
n=${1:?client259.sh <first run number>}
for i in $(seq $n $((n + 3))); do [ -e $L/t2-r$i ] && { say "t2-r$i exists"; exit 1; }; done
csrc() { $SSHC cat /sys/module/nfs/srcversion; }
arm() {	# arm I|O|B
	if [ $1 = I ]; then
		[ "$(csrc)" = $IV ] || $SSHC "NFSM='$NFSM' /root/zc-csunrpc/cswap131.sh stock 2>&1 | tail -1" > $G/swap.txt
		[ "$(csrc)" = $IV ] || { say "the client is not on I"; return 1; }
		say "arm I: client nfs $(csrc)"; return 0
	fi
	[ "$(csrc)" = $WV ] || $SSHC "NFSM='$NFSM' /root/zc-csunrpc/cswap131.sh $H/root/ 2>&1 | tail -1" > $G/swap.txt
	[ "$(csrc)" = $WV ] || { say "the client is not on H259"; return 1; }
	$SSHC "echo $([ $1 = B ] && echo 1 || echo 0) > /sys/module/nfs/parameters/direct_write_batching"
	say "arm $1: client nfs $(csrc), direct_write_batching $($SSHC cat /sys/module/nfs/parameters/direct_write_batching), direct_read_batching $($SSHC cat /sys/module/nfs/parameters/direct_read_batching)"
}
CC="$R/odirect259.py $F/250-nfs-page-batch/odirect250.py"
DWB=1 WSIZE=65536 CLIENT_CHECK="$CC" $F/212-client-tx-sock/verify-rs.sh $H $V > $G/verify-libaio.out 2>&1
say "verify on B, libaio: $(grep -E 'verify-rs (PASS|FAIL)' $G/verify-libaio.out | sed 's/^[0-9:]* //'); $(grep -h 'odirect2' $G/verify-libaio.out | sed 's/^[0-9:]* //' | tr '\n' ' '); $(grep 'new kernel warnings' $G/verify-libaio.out | sed 's/^[0-9:]* //')"
DWB=1 WSIZE=65536 ENGINE=io_uring FIO_EXTRA=--fixedbufs=1 CLIENT_CHECK="$CC" \
	$F/212-client-tx-sock/verify-rs.sh $H $V > $G/verify-uring.out 2>&1
say "verify on B, io_uring fixedbufs: $(grep -E 'verify-rs (PASS|FAIL)' $G/verify-uring.out | sed 's/^[0-9:]* //'); $(grep -h 'odirect2' $G/verify-uring.out | sed 's/^[0-9:]* //' | tr '\n' ' '); $(grep 'new kernel warnings' $G/verify-uring.out | sed 's/^[0-9:]* //')"
grep -q 'verify-rs PASS' $G/verify-libaio.out && grep -q 'verify-rs PASS' $G/verify-uring.out ||
	{ say "integrity failed: no A/B"; arm I; exit 1; }
for a in O B B O; do
	arm $a || break
	$R/profwrite259.sh $n "round 259 $a" > $G/t2-r$n.prof 2>&1
	say "$a $(grep "t2-r$n:" $G/t2-r$n.prof | sed 's/^[0-9:]* //')"
	say "$a $(grep ' client:' $G/t2-r$n.prof | sed 's/^[0-9:]* //')"
	say "$a $(grep ' server:' $G/t2-r$n.prof | sed 's/^[0-9:]* //')"
	say "$a leaves: $(head -8 $L/t2-r$n/cleaf-all.txt | awk '{printf "%s %s, ", $4, $1}')"
	n=$((n + 1))
done
arm I
./settled.sh audit rest 2>&1 | tail -1
say "client259 all done (client back on I)"
