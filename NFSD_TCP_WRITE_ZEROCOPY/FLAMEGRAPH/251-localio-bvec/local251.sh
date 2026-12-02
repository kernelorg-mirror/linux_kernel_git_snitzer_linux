#!/bin/bash
# local251.sh: FLAMEGRAPH round 251, LOCALIO's batched O_DIRECT I/O from
# io_uring's registered buffers (Mike, 2 December: "lets work through
# each of the 3 Next steps").  Round 250 found that
# nfs_local_direct_pgio() takes one bvec segment, a page, a batch.  All
# on the client, which runs nfsd (559's) and mounts its own export
# (/mnt/nvme0n1/zc251, a ScaleFlux drive) at 127.0.0.1, so its I/O goes
# by LOCALIO.  Stacks: H (/root/zc-ckern/H251: 559's own with
# e0f10f9ef0261 and e7ddea05a6d5e, the fix) and A (/root/zc-ckern/H250b,
# round 250's, without it).  nfs.localio_direct_request_batching is
# read-only, so each arm reloads the stack with its option in
# /etc/modprobe.d/zc-nfs-251.conf:
#   P  H, batching off (one request a page)
#   A  H250b, batching on (one page a batch from a bvec)
#   B  H, batching on (the fix)
# 1. Integrity on B: fio crc32c, writes and reads verified, on io_uring
#    with fixedbufs and on libaio, 4 KiB, 256 KiB and 1 MiB, then
#    odirect250.py.  Nothing else unless it passes.
# 2. P A B B A P: 1 MiB O_DIRECT reads, then writes, io_uring with
#    fixedbufs, 8 jobs 16 deep, 20 s each on 8 files of 4 GiB, with
#    perf stat's cycles over all the client's CPUs for 10 s from the 6th
#    second (cycles a MiB moved) and bpftrace's count of LOCALIO's
#    batched headers and bytes (nfs_local_direct_pgio's return).
# The client is put back on its updates/ stack after, the export and
# files removed.
set -u
X=/home/serviceadmin/snitm/kernel/linux/NFSD_TCP_WRITE_ZEROCOPY/xeu-rig; cd "$X" || exit 1
. ./common.sh > /dev/null 2>&1
R=$X/../FLAMEGRAPH/251-localio-bvec G=$L/local-251; mkdir -p $G
say() { echo "$(date +%T) $*"; }
NFSM='sunrpc nfsv3 nfsv4 nfs_layout_flexfiles rpcsec_gss_krb5 rpcrdma'
E=/mnt/nvme0n1/zc251 M=/mnt/zc251 CONF=/etc/modprobe.d/zc-nfs-251.conf
c() { $SSHC "$@"; }
umnt() { c "mountpoint -q $M && umount $M; true"; }
mnt() { c "mkdir -p $M && mount -t nfs -o vers=3,nolock,proto=tcp,sec=sys 127.0.0.1:$E $M" || { say "mount failed"; return 1; }; }
arm() {	# arm P|A|B
	local root b
	case $1 in P) root=/root/zc-ckern/H251/root/ b=0 ;; A) root=/root/zc-ckern/H250b/root/ b=1 ;; B) root=/root/zc-ckern/H251/root/ b=1 ;; esac
	umnt
	c "echo 'options nfs localio_direct_request_batching=$b' > $CONF; NFSM='$NFSM' /root/zc-csunrpc/cswap131.sh $root 2>&1 | tail -1" > $G/swap.txt
	say "arm $1: nfs $(c cat /sys/module/nfs/srcversion), localio_direct_request_batching $(c cat /sys/module/nfs/parameters/localio_direct_request_batching), localio_enabled $(c cat /sys/module/nfs/parameters/localio_enabled)"
	mnt
}
cleanup() {
	umnt
	c "rm -f $CONF; NFSM='$NFSM' /root/zc-csunrpc/cswap131.sh stock 2>&1 | tail -1 >/dev/null; exportfs -u 127.0.0.1:$E; rm -rf $E $M"
	say "client back: nfs $(c cat /sys/module/nfs/srcversion), direct_read_batching $(c cat /sys/module/nfs/parameters/direct_read_batching)"
}
c "grep -q ' nfs ' /proc/mounts" && { say "the client has an NFS mount: stop"; exit 1; }
c "mkdir -p $E && chmod 777 $E && exportfs -o rw,sync,no_root_squash,insecure,no_subtree_check,fsid=9251 127.0.0.1:$E" || exit 1
F="--directory=$M --direct=1 --group_reporting --output-format=json"
fio_sum() { python3 -c '
import json, sys
t = open(sys.argv[1]).read(); t = t[t.index("{"):]
j = json.loads(t)["jobs"][0]
print("error %d, read %.2f GiB %.2f GB/s, written %.2f GiB %.2f GB/s" % (j["error"], j["read"]["io_bytes"] / 2**30, j["read"]["bw_bytes"] / 1e9, j["write"]["io_bytes"] / 2**30, j["write"]["bw_bytes"] / 1e9))' $1 2>&1 | tail -1; }
# 1. integrity on B
arm B || { cleanup; exit 1; }
ok=1 k=0
for eng in "io_uring --fixedbufs=1" libaio; do
	for bs in 4k 256k 1m; do
		k=$((k + 1)); j=$G/verify-$k.json
		c "fio --name=v$bs --ioengine=$eng $F --rw=randwrite --bs=$bs --size=1g --numjobs=4 --iodepth=16 --verify=crc32c --verify_fatal=1 --do_verify=1" > $j 2> $j.err; rc=$?
		k=$((k + 1)); j2=$G/verify-$k.json
		c "fio --name=v$bs --ioengine=$eng $F --rw=randread --bs=$bs --size=1g --numjobs=4 --iodepth=16 --verify=crc32c --verify_fatal=1 --verify_only=1" > $j2 2> $j2.err; rc2=$?
		say "verify ${eng%% *} $bs: write+verify exit $rc ($(fio_sum $j)); read verify exit $rc2 ($(fio_sum $j2))"
		[ $rc = 0 ] && [ $rc2 = 0 ] || ok=0
		c "rm -f $M/v$bs.*"
	done
done
c "cat > /root/zc-ckern/odirect250.py" < $X/../FLAMEGRAPH/250-nfs-page-batch/odirect250.py
od=$(c "python3 /root/zc-ckern/odirect250.py $M" 2>&1 | tail -3 | tr '\n' ' ')
say "odirect250.py: $od"
[[ "$od" == *", 0 mismatched"* ]] || ok=0
say "new kernel warnings on the client: $(c "dmesg --since '-10 min' 2>/dev/null | grep -c -E 'WARNING|BUG|Oops|Call Trace'")"
[ $ok = 1 ] || { say "integrity failed: no A/B"; cleanup; exit 1; }
# 2. the A/B
c "fio --name=fill --ioengine=libaio $F --rw=write --bs=1m --size=4g --numjobs=8 --iodepth=16" > $G/fill.json 2>&1
say "filled: $(fio_sum $G/fill.json)"
n=0
for a in P A B B A P; do
	n=$((n + 1)); arm $a || break
	for rw in read write; do
		j=$G/$n-$a-$rw.json
		c "fio --name=fill --ioengine=io_uring --fixedbufs=1 $F --rw=$rw --bs=1m --size=4g --numjobs=8 --iodepth=16 --time_based --runtime=20 > /tmp/zc251.json 2>&1 & p=\$!
			sleep 6; perf stat -a -x, -e cycles -o /tmp/zc251.stat -- sleep 10 > /dev/null 2>&1 &
			timeout 8 bpftrace -q -e 'kretprobe:nfs_local_direct_pgio /retval > 0/ { @n = count(); @b = sum(retval); } interval:s:5 { exit(); }' > /tmp/zc251.bt 2>&1
			wait; cat /tmp/zc251.json" > $j 2>/dev/null
		c "cat /tmp/zc251.stat /tmp/zc251.bt" > $G/$n-$a-$rw.stat
		cyc=$(awk -F, '$3 == "cycles" {print $1}' $G/$n-$a-$rw.stat)
		bw=$(python3 -c 'import json,sys; t=open(sys.argv[1]).read(); t=t[t.index("{"):]; j=json.loads(t)["jobs"][0]; print(j[sys.argv[2]]["bw_bytes"])' $j $rw 2>/dev/null)
		nb=$(awk '/^@n:/ {print $2}' $G/$n-$a-$rw.stat); sb=$(awk '/^@b:/ {print $2}' $G/$n-$a-$rw.stat)
		say "$a $rw: $(awk -v b=${bw:-0} 'BEGIN {printf "%.2f GB/s", b / 1e9}'), $(awk -v c=${cyc:-0} -v b=${bw:-1} 'BEGIN {printf "%.0f k cycles a MiB", c / 10 / (b / 1048576) / 1e3}'); batched headers in 5 s ${nb:-0}, $(awk -v n=${nb:-0} -v s=${sb:-0} 'BEGIN {printf "%.0f KiB each", n ? s / n / 1024 : 0}')"
	done
done
cleanup
say "local251 all done"
