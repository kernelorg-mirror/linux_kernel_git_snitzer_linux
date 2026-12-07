#!/bin/bash
# client255.sh <first run>: FLAMEGRAPH round 255, part 2, on the client
# by RPC.  N: /root/zc-ckern/H255 (559's own with round 250's, 251's and
# 255's commits, to 76583e7beed01; nfs 9092), against I, the stack in the
# client's updates/ (H250b, round 250's; nfs 44B7), both with
# nfs.direct_read_batching=1 from /etc/modprobe.d/zc-nfs.conf.
# 1. verify-rs.sh on N with fio on io_uring with fixedbufs, and
#    odirect250.py after it.  Its mount takes the default rsize, so its
#    256 KiB and 4 KiB NOWAIT reads are admitted: the 256 KiB ones batch
#    by RPC, the 4 KiB ones do not (one page).  Nothing else unless it
#    passes.
# 2. IOPS (settled-iops.sh, nfs4k.sh at iodepth 96, io_uring with
#    registered buffers: 4 KiB NOWAIT reads), I N N I.
# 3. A READ pass and the WRITE pass on N.  Then the client back on I.
set -u
X=/home/serviceadmin/snitm/kernel/linux/NFSD_TCP_WRITE_ZEROCOPY/xeu-rig; cd "$X" || exit 1
. ./common.sh > /dev/null 2>&1
F=$X/../FLAMEGRAPH G=$L/client-255; mkdir -p $G
say() { echo "$(date +%T) $*"; }
H=/root/zc-ckern/H255 V=4CA9C7895BFF9DC6689D3E9 NV=90925D138A16333686A136B IV=44B7F4F94F0B08E40D59806
NFSM='sunrpc nfsv3 nfsv4 nfs_layout_flexfiles rpcsec_gss_krb5 rpcrdma'
n=${1:?client255.sh <first run number>}
for i in $(seq $n $((n + 5))); do [ -e $L/t2-r$i ] && { say "t2-r$i exists"; exit 1; }; done
csrc() { $SSHC cat /sys/module/nfs/srcversion; }
arm() {	# arm I|N
	case $1 in
	I) [ "$(csrc)" = $IV ] || $SSHC "NFSM='$NFSM' /root/zc-csunrpc/cswap131.sh stock 2>&1 | tail -1" > $G/swap.txt ;;
	N) [ "$(csrc)" = $NV ] || $SSHC "NFSM='$NFSM' /root/zc-csunrpc/cswap131.sh $H/root/ 2>&1 | tail -1" > $G/swap.txt ;;
	esac
	local w=$([ $1 = I ] && echo $IV || echo $NV)
	[ "$(csrc)" = $w ] || { say "the client is not on $1"; return 1; }
	say "arm $1: client nfs $(csrc), direct_read_batching $($SSHC cat /sys/module/nfs/parameters/direct_read_batching)"
}
DRB=1 ENGINE=io_uring FIO_EXTRA=--fixedbufs=1 CLIENT_CHECK=$F/250-nfs-page-batch/odirect250.py \
	$F/212-client-tx-sock/verify-rs.sh $H $V > $G/verify.out 2>&1
say "verify on N: $(grep -E 'verify-rs (PASS|FAIL)' $G/verify.out | sed 's/^[0-9:]* //'); $(grep -h 'odirect250' $G/verify.out | sed 's/^[0-9:]* //'); $(grep 'new kernel warnings' $G/verify.out | sed 's/^[0-9:]* //')"
grep -q 'verify-rs PASS' $G/verify.out || { say "integrity failed: no A/B"; arm I; exit 1; }
for a in I N N I; do
	arm $a || break
	./settled-iops.sh run ../FLAMEGRAPH/108-4k-randread/nfs4k.sh $n:96 > $G/t2-r$n.log 2>&1
	say "$a IOPS $(grep -E "t2-r$n " $G/t2-r$n.log | tail -1 | cut -d' ' -f2-)"
	n=$((n + 1))
done
arm N && ./read-check.sh $n > $G/t2-r$n.log 2>&1
say "N READ $(grep -h 'read check' $G/t2-r$n.log | tail -1 | sed 's/.*read check: //')"
n=$((n + 1))
arm N && ./write-check.sh $n > $G/t2-r$n.log 2>&1
say "N WRITE $(grep -i 'write check' $G/t2-r$n.log | tail -1 | sed 's/.*write check: //')"
arm I
./settled.sh audit rest 2>&1 | tail -1
say "client255 all done (client back on I)"
