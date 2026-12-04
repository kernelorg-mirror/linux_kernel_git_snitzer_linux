#!/bin/bash
# nowait255.sh: FLAMEGRAPH round 255, a NOWAIT O_DIRECT READ batched from a
# bvec (Mike, 2 December: "feel free to work on batching for NOWAIT reads
# as a continuation of this batching").  Round 251 found that io_uring's
# reads by LOCALIO never batch: io_uring tries each NOWAIT first, LOCALIO
# completes it inline, and batching skipped NOWAIT.  3fa01a6626c11
# batches a NOWAIT READ from a bvec, and 3eefb4d63e104 leaves an I/O of
# one page to the ordinary scheduler.  On tardis2 as round 251, its own
# export at 127.0.0.1, LOCALIO batching on in both arms:
#   H  /var/tmp/zc-run-logs/nfs-251-H (e53960baa3e8c): NOWAIT never batches
#   N  /var/tmp/zc-run-logs/nfs-255-N (3eefb4d63e104): it does
# 1. Integrity on N: fio crc32c on io_uring with fixedbufs (the NOWAIT
#    reads) and on libaio, 4 KiB, 256 KiB and 1 MiB, the page cache
#    dropped before each read so that XFS's extent maps are cold and some
#    NOWAIT reads are refused at issue and retried by io-wq; bpftrace
#    counts batched headers and LOCALIO's -EAGAIN refusals meanwhile.
#    Then odirect250.py.  Nothing else unless it all passes.
# 2. H N N H: 1 MiB O_DIRECT reads and writes from io_uring's registered
#    buffers, cycles a MiB and batch sizes, as round 251.
set -u
X=/home/serviceadmin/snitm/kernel/linux/NFSD_TCP_WRITE_ZEROCOPY/xeu-rig; cd "$X" || exit 1
. ./common.sh > /dev/null 2>&1
R=$X/../FLAMEGRAPH/255-nowait-batch G=$L/nowait-255; mkdir -p $G
say() { echo "$(date +%T) $*"; }
E=/hs/nvme0/zc255 M=/mnt/zc255
umnt() { mountpoint -q $M && umount $M; true; }
unload() { for m in nfsv3 nfs; do lsmod | grep -q "^$m " && rmmod $m; done; true; }
arm() {	# arm H|N
	local d b=1
	case $1 in H) d=$L/nfs-251-H ;; N) d=$L/nfs-255-N ;; esac
	umnt; unload
	modprobe -a nfs_dio nfs_acl || return 1
	insmod $d/fs/nfs/nfs.ko localio_direct_request_batching=$b || return 1
	insmod $d/fs/nfs/nfsv3.ko || return 1
	mkdir -p $M && mount -t nfs -o vers=3,nolock,proto=tcp,sec=sys 127.0.0.1:$E $M || { say "mount failed"; return 1; }
	say "arm $1: nfs $(cat /sys/module/nfs/srcversion), localio_direct_request_batching $(cat /sys/module/nfs/parameters/localio_direct_request_batching), localio_enabled $(cat /sys/module/nfs/parameters/localio_enabled)"
}
cleanup() {
	umnt; unload
	lsmod | grep -q '^nfs_dio ' && rmmod nfs_dio
	exportfs -u 127.0.0.1:$E 2>/dev/null; rm -rf $E; rmdir $M 2>/dev/null
	say "after: NFS client modules loaded: $(lsmod | grep -c -E '^(nfs|nfsv3) '); $(./settled.sh audit rest 2>&1 | tail -1)"
}
[ "$(cat /sys/kernel/kexec_crash_loaded)" = 1 ] || { say "kdump not armed"; exit 1; }
grep -q ' nfs ' /proc/mounts && { say "tardis2 has an NFS mount: stop"; exit 1; }
mountpoint -q /hs/nvme0 || { say "/hs/nvme0 is not mounted"; exit 1; }
dmesg > $G/dmesg.0
mkdir -p $E && chmod 777 $E && exportfs -o rw,sync,no_root_squash,insecure,no_subtree_check,fsid=9255 127.0.0.1:$E || exit 1
F="--directory=$M --direct=1 --group_reporting --output-format=json"
fio_sum() { python3 -c '
import json, sys
t = open(sys.argv[1]).read(); t = t[t.index("{"):]
j = json.loads(t)["jobs"][0]
print("error %d, read %.2f GiB %.2f GB/s, written %.2f GiB %.2f GB/s" % (j["error"], j["read"]["io_bytes"] / 2**30, j["read"]["bw_bytes"] / 1e9, j["write"]["io_bytes"] / 2**30, j["write"]["bw_bytes"] / 1e9))' $1 2>&1 | tail -1; }
warns() { dmesg | diff $G/dmesg.0 - | grep -c -i -E 'WARNING|BUG|Oops|Call Trace|hung|timed out'; }
# 1. integrity on N
arm N || { cleanup; exit 1; }
ok=1 k=0
for eng in "io_uring --fixedbufs=1" libaio; do
	for bs in 4k 256k 1m; do
		k=$((k + 1)); j=$G/verify-$k.json
		fio --name=v$bs --ioengine=$eng $F --rw=randwrite --bs=$bs --size=1g --numjobs=4 --iodepth=16 --verify=crc32c --verify_fatal=1 --do_verify=1 > $j 2> $j.err; rc=$?
		k=$((k + 1)); j2=$G/verify-$k.json
		sync; echo 3 > /proc/sys/vm/drop_caches
		timeout 60 bpftrace -q -e 'kretprobe:nfs_local_direct_pgio /retval > 0/ { @batched = count(); @bytes = sum(retval); } kretprobe:nfs_local_doio /(int64)retval == -11/ { @refused = count(); }' > $G/verify-$k.bt 2>&1 & bt=$!
		sleep 3
		fio --name=v$bs --ioengine=$eng $F --rw=randread --bs=$bs --size=1g --numjobs=4 --iodepth=16 --verify=crc32c --verify_fatal=1 --verify_only=1 > $j2 2> $j2.err; rc2=$?
		kill -INT $bt 2>/dev/null; wait $bt 2>/dev/null
		say "verify ${eng%% *} $bs: write+verify exit $rc ($(fio_sum $j)); read verify exit $rc2 ($(fio_sum $j2)); batched $(awk '/^@batched:/ {print $2}' $G/verify-$k.bt), $(awk '/^@bytes:/ {b=$2} /^@batched:/ {n=$2} END {printf "%.0f KiB each", n ? b / n / 1024 : 0}' $G/verify-$k.bt), refused $(awk '/^@refused:/ {print $2}' $G/verify-$k.bt)"
		[ $rc = 0 ] && [ $rc2 = 0 ] || ok=0
		rm -f $M/v$bs.*
	done
done
od=$(python3 $X/../FLAMEGRAPH/250-nfs-page-batch/odirect250.py $M 2>&1 | tail -3 | tr '\n' ' ')
say "odirect250.py: $od"
[[ "$od" == *", 0 mismatched"* ]] || ok=0
say "new kernel warnings: $(warns)"
[ "$(warns)" = 0 ] || ok=0
[ $ok = 1 ] || { say "integrity failed: no A/B"; cleanup; exit 1; }
# 2. the A/B
fio --name=fill --ioengine=libaio $F --rw=write --bs=1m --size=4g --numjobs=8 --iodepth=16 > $G/fill.json 2>&1
say "filled: $(fio_sum $G/fill.json)"
n=0
for a in H N N H; do
	n=$((n + 1)); arm $a || break
	for rw in read write; do
		j=$G/$n-$a-$rw.json
		fio --name=fill --ioengine=io_uring --fixedbufs=1 $F --rw=$rw --bs=1m --size=4g --numjobs=8 --iodepth=16 --time_based --runtime=20 > $j 2>&1 & p=$!
		sleep 6
		perf stat -a -x, -e cycles -o $G/$n-$a-$rw.stat -- sleep 10 > /dev/null 2>&1 & q=$!
		timeout 8 bpftrace -q -e 'kretprobe:nfs_local_direct_pgio /retval > 0/ { @n = count(); @b = sum(retval); } interval:s:5 { exit(); }' > $G/$n-$a-$rw.bt 2>&1
		wait $p $q
		cyc=$(awk -F, '$3 == "cycles" {print $1}' $G/$n-$a-$rw.stat)
		bw=$(python3 -c 'import json,sys; t=open(sys.argv[1]).read(); t=t[t.index("{"):]; j=json.loads(t)["jobs"][0]; print(j[sys.argv[2]]["bw_bytes"])' $j $rw 2>/dev/null)
		nb=$(awk '/^@n:/ {print $2}' $G/$n-$a-$rw.bt); sb=$(awk '/^@b:/ {print $2}' $G/$n-$a-$rw.bt)
		say "$a $rw: $(awk -v b=${bw:-0} 'BEGIN {printf "%.2f GB/s", b / 1e9}'), $(awk -v c=${cyc:-0} -v b=${bw:-1} 'BEGIN {printf "%.0f k cycles a MiB", c / 10 / (b / 1048576) / 1e3}'); batched headers in 5 s ${nb:-0}, $(awk -v n=${nb:-0} -v s=${sb:-0} 'BEGIN {printf "%.0f KiB each", n ? s / n / 1024 : 0}')"
	done
done
say "new kernel warnings: $(warns)"
cleanup
say "nowait255 all done"
