#!/bin/bash
# ab250.sh <first run>: FLAMEGRAPH round 250, an O_DIRECT READ's pages
# in one header over RPC (Mike, 2 December: "start round 250 for the
# nfs_page requests").  The client's stack H (/root/zc-ckern/H250b:
# 559's own source with 9acb465704eae, "NFS: Batch an O_DIRECT READ's
# pages into one header over RPC"; sunrpc 4CA9, nfs 44B7), its
# nfs.direct_read_batching switched at run time: O off, B on.
#
# 1. Integrity, nothing else unless all pass: verify-rs.sh on H with
#    batching on, fio on libaio with odirect250.py after it (O_DIRECT
#    READs at odd offsets, lengths and buffer alignments, and across
#    EOF, checked byte for byte), then on io_uring with fixedbufs (the
#    READ pass's engine); and odirect250.py with batching off.
# 2. READ passes through prof-read.sh, O B B O.
# 3. IOPS (settled-iops.sh, nfs4k.sh at iodepth 96), O B B O.
# 4. The WRITE pass on B.  The client is left on H with batching on
#    (not persistent: a boot loads 559's own).
set -u
X=/home/serviceadmin/snitm/kernel/linux/NFSD_TCP_WRITE_ZEROCOPY/xeu-rig; cd "$X" || exit 1
. ./common.sh > /dev/null 2>&1
F=$X/../FLAMEGRAPH G=$L/ab-250; mkdir -p $G
say() { echo "$(date +%T) $*"; }
H=/root/zc-ckern/H250b V=4CA9C7895BFF9DC6689D3E9 NV=44B7F4F94F0B08E40D59806
NFSM='sunrpc nfsv3 nfsv4 nfs_layout_flexfiles rpcsec_gss_krb5 rpcrdma'
n=${1:?ab250.sh <first run number>}
for i in $(seq $n $((n + 8))); do [ -e $L/t2-r$i ] && { say "t2-r$i exists"; exit 1; }; done
# sunrpc's source is 559's in every build of this round: tell H by nfs
csrc() { $SSHC cat /sys/module/nfs/srcversion; }
arm() {	# arm O|B
	[ "$(csrc)" = $NV ] || $SSHC "NFSM='$NFSM' /root/zc-csunrpc/cswap131.sh $H/root/ 2>&1 | tail -1" > $G/swap.txt
	[ "$(csrc)" = $NV ] || { say "the client is not on H"; return 1; }
	$SSHC "echo $([ $1 = B ] && echo 1 || echo 0) > /sys/module/nfs/parameters/direct_read_batching"
	say "arm $1: client sunrpc $($SSHC cat /sys/module/sunrpc/srcversion), nfs $(csrc), direct_read_batching $($SSHC cat /sys/module/nfs/parameters/direct_read_batching)"
}
VR=$F/212-client-tx-sock/verify-rs.sh CK=$F/250-nfs-page-batch/odirect250.py
ok=1
check() {	# check <name> <env>...
	local name=$1; shift
	env "$@" $VR $H $V > $G/verify-$name.out 2>&1
	say "verify $name: $(grep -E 'verify-rs (PASS|FAIL)' $G/verify-$name.out | sed 's/^[0-9:]* //'); $(grep -h 'odirect250' $G/verify-$name.out | sed 's/^[0-9:]* //'); $(grep 'new kernel warnings' $G/verify-$name.out | sed 's/^[0-9:]* //')"
	grep -q 'verify-rs PASS' $G/verify-$name.out || ok=0
}
check b-libaio DRB=1 CLIENT_CHECK=$CK
check b-uring DRB=1 ENGINE=io_uring FIO_EXTRA=--fixedbufs=1
check o-libaio DRB=0 CLIENT_CHECK=$CK
[ $ok = 1 ] || { say "integrity failed: no A/B"; exit 1; }
for a in O B B O; do
	arm $a || break
	./prof-read.sh $n "client $a" > $G/t2-r$n.out 2>&1
	say "$a READ $(grep -E '^[0-9:]+ t2-r' $G/t2-r$n.out | sed 's/^[0-9:]* //')"
	say "  $a $(grep -E 'client:' $G/t2-r$n.out | sed 's/^[0-9:]* //')"
	say "  $a leaves: $(grep -E ' (__pi_memcpy|nfs_page_create|nfs_clear_request|nfs_release_request|nfs_page_group_lock|__list_del_entry_valid_or_report|_raw_spin_lock|put_page|__folio_put|iov_iter_get_pages_alloc2|__iov_iter_get_pages_alloc)$' $L/t2-r$n/cleaf-all.txt | awk '{printf "%s %s; ", $4, $1}')"
	n=$((n + 1))
	# round 250's first B passes read 10.47 GB/s (4 KiB READs from a bvec)
	gbs=$(grep -E '^[0-9:]+ t2-r' $G/t2-r$((n - 1)).out | grep -oE 'total [0-9.]+' | awk '{print int($2)}')
	[ $a = B ] && [ "${gbs:-0}" -lt 60 ] && { say "B read ${gbs:-?} GB/s: stop"; exit 1; }
done
for a in O B B O; do
	arm $a || break
	./settled-iops.sh run ../FLAMEGRAPH/108-4k-randread/nfs4k.sh $n:96 > $G/t2-r$n.log 2>&1
	say "$a IOPS $(grep -E "t2-r$n " $G/t2-r$n.log | tail -1 | cut -d' ' -f2-)"
	n=$((n + 1))
done
arm B && ./write-check.sh $n > $G/t2-r$n.log 2>&1
say "B WRITE $(grep -i 'write check' $G/t2-r$n.log | tail -1 | sed 's/.*write check: //')"
./settled.sh audit rest 2>&1 | tail -1
say "ab250 all done (client left on H, batching on)"
