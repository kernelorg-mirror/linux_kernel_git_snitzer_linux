#!/bin/bash
# verify-rs.sh: FLAMEGRAPH round 212, candidate 1's data check before
# any A/B.  The client on R (/root/zc-ckern/HR: the updates/ stack with
# b171560bd0e01, "SUNRPC: Receive a TCP stream's replies with
# ->read_sock", sunrpc F238951205CC4D86160F24B), one export of its own
# (/hs/nvme0/zcverify, fsid 9212) mounted from port a's address as the
# rig mounts (NFSv3, TCP, nconnect 12), and fio with crc32c checksums:
# 4 KiB random writes read back and checked, then 256 KiB, then both
# sets read again and checked at iodepth 64 by 8 jobs each.  Then the
# mount, the export and the files are removed and the client is put
# back on its updates/ stack.  verify-rs.sh [<build> <sunrpc srcversion>]
# checks another build the same way (P: /root/zc-ckern/HP, 8E28...).
# NT_MIN, if set, is written to the build's sunrpc.xs_tcp_nt_copy_min
# after the swap (FLAMEGRAPH round 249: 1 copies every reply's pages
# with non-temporal stores).  DRB, if set, is written to the build's
# nfs.direct_read_batching (round 250), and ENGINE replaces fio's libaio
# (io_uring with fixedbufs is the READ pass's engine, FIO_EXTRA its
# flags).  CLIENT_CHECK, local scripts (one or several, by spaces), is
# copied to the client and each run there with the mount's directory
# after fio's checks; one that exits non-zero fails the check.  DWB, if
# set, is written to nfs.direct_write_batching (round 259), and WSIZE is
# the mount's wsize (the default, the server's largest, otherwise).
cd /home/serviceadmin/snitm/kernel/linux/NFSD_TCP_WRITE_ZEROCOPY/xeu-rig || exit 1
. ./common.sh > /dev/null 2>&1
say() { echo "$(date +%T) $*"; }
NFSM='sunrpc nfsv3 nfsv4 nfs_layout_flexfiles rpcsec_gss_krb5 rpcrdma'
H=${1:-/root/zc-ckern/HR}; V=${2:-F238951205CC4D86160F24B}
E=/hs/nvme0/zcverify; M=/mnt/zc-verify; srv=${SRVP[a]}; cli=${CLIP[a]}
mountpoint -q /hs/nvme0 || { say "/hs/nvme0 is not mounted"; exit 1; }
say "arm $H: $($SSHC "NFSM='$NFSM' /root/zc-csunrpc/cswap131.sh $H/root/ 2>&1 | tail -1"); client sunrpc $($SSHC cat /sys/module/sunrpc/srcversion)"
[ "$($SSHC cat /sys/module/sunrpc/srcversion)" = $V ] || { say "the client is not on $H"; exit 1; }
if [ -n "${NT_MIN:-}" ]; then
	$SSHC "echo $NT_MIN > /sys/module/sunrpc/parameters/xs_tcp_nt_copy_min" || exit 1
	say "xs_tcp_nt_copy_min $($SSHC cat /sys/module/sunrpc/parameters/xs_tcp_nt_copy_min)"
fi
if [ -n "${DRB:-}" ]; then
	$SSHC "echo $DRB > /sys/module/nfs/parameters/direct_read_batching" || exit 1
	say "direct_read_batching $($SSHC cat /sys/module/nfs/parameters/direct_read_batching)"
fi
if [ -n "${DWB:-}" ]; then
	$SSHC "echo $DWB > /sys/module/nfs/parameters/direct_write_batching" || exit 1
	say "direct_write_batching $($SSHC cat /sys/module/nfs/parameters/direct_write_batching)"
fi
mkdir -p $E && chmod 777 $E
exportfs -o rw,sync,no_root_squash,insecure,no_subtree_check,fsid=9212 "$cli:$E" || exit 1
$SSHC "mkdir -p $M && mount -t nfs -o vers=3,nolock,proto=tcp,sec=sys,nconnect=12${WSIZE:+,wsize=$WSIZE} $srv:$E $M" || { say "mount failed"; exportfs -u "$cli:$E"; exit 1; }
G=/var/tmp/zc-run-logs/verify-rs-212-$(basename $H)${NT_MIN:+-nt$NT_MIN}${DRB:+-drb$DRB}${DWB:+-dwb$DWB}${WSIZE:+-w$WSIZE}${ENGINE:+-$ENGINE}; mkdir -p $G; k=0
F="--directory=$M --ioengine=${ENGINE:-libaio}${FIO_EXTRA:+ $FIO_EXTRA} --direct=1 --verify=crc32c --verify_fatal=1 --group_reporting --output-format=json"
run() { local name=$1; shift; k=$((k + 1)); local j=$G/$k-$name.json
	$SSHC "fio --name=$name $F $*" > $j 2> $j.err; local rc=$?
	say "$name ($*): exit $rc, $(python3 -c '
import json, sys
t = open(sys.argv[1]).read(); t = t[t.index("{"):]
j = json.loads(t)["jobs"][0]
print("error %d, written %.2f GiB, read %.2f GiB, %.1f s" % (j["error"], j["write"]["io_bytes"] / 2**30, j["read"]["io_bytes"] / 2**30, j["job_runtime"] / 1000))
' $j 2>&1 | tail -1)"
	grep -i 'fail\|bad\|wanted\|error' $j.err | head -5; return $rc; }
ok=1
run w4k --rw=randwrite --bs=4k --size=512m --numjobs=8 --iodepth=32 --do_verify=1 || ok=0
run w256k --rw=randwrite --bs=256k --size=2g --numjobs=4 --iodepth=16 --do_verify=1 || ok=0
run w4k --rw=randread --bs=4k --size=512m --numjobs=8 --iodepth=64 --verify_only=1 || ok=0
run w256k --rw=randread --bs=256k --size=2g --numjobs=4 --iodepth=64 --verify_only=1 || ok=0
for c in ${CLIENT_CHECK:-}; do
	$SSHC "cat > /root/zc-ckern/$(basename $c)" < $c
	$SSHC "python3 /root/zc-ckern/$(basename $c) $M" > $G/client-check-$(basename $c).txt 2>&1 || ok=0
	say "$(basename $c): $(tail -6 $G/client-check-$(basename $c).txt | tr '\n' ' ')"
done
$SSHC "umount $M" ; exportfs -u "$cli:$E"; rm -rf $E
say "arm B: $($SSHC "NFSM='$NFSM' /root/zc-csunrpc/cswap131.sh stock 2>&1 | tail -1"); client sunrpc $($SSHC cat /sys/module/sunrpc/srcversion)"
say "new kernel warnings on the client: $($SSHC "dmesg --since '-15 min' 2>/dev/null | grep -c -E 'WARNING|BUG|Oops|Call Trace|RPC: .*error|not responding|server .* OK'")"
./settled.sh audit rest 2>&1 | tail -1
[ $ok = 1 ] && say "verify-rs PASS" || say "verify-rs FAIL"
say "verify-rs all done"
