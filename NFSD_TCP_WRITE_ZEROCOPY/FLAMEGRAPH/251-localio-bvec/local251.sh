#!/bin/bash
# local251.sh: FLAMEGRAPH round 251, LOCALIO's batched O_DIRECT I/O from
# io_uring's registered buffers (Mike, 2 December: "lets work through
# each of the 3 Next steps"; "use this tardis2 as the client rather than
# 106").  Round 250 found that nfs_local_direct_pgio() takes one bvec
# segment, a page, a batch.  All on tardis2: it mounts its own export
# (/hs/nvme0/zc251) at 127.0.0.1, so its I/O goes by LOCALIO to its own
# nfsd and drive.  NFS client modules built by build251.sh for 558:
# H (/var/tmp/zc-run-logs/nfs-251-H, e53960baa3e8c: round 250's and the
# fix) and A (nfs-251-A, e53960baa3e8c~1: without the fix).
# nfs.localio_direct_request_batching is read-only, so each arm loads
# nfs.ko with it (insmod):
#   P  H, batching off (one request a page)
#   A  A, batching on (one page a batch from a bvec)
#   B  H, batching on (the fix)
# 1. Integrity on B: fio crc32c, writes and reads verified, on io_uring
#    with fixedbufs and on libaio, 4 KiB, 256 KiB and 1 MiB, then
#    odirect250.py.  Nothing else unless it passes.
# 2. P A B B A P: 1 MiB O_DIRECT reads, then writes, io_uring with
#    fixedbufs, 8 jobs 16 deep, 20 s each on 8 files of 4 GiB, with
#    perf stat's cycles over all tardis2's CPUs for 10 s from the 6th
#    second (cycles a MiB moved) and bpftrace's count of LOCALIO's
#    batched headers and bytes (nfs_local_direct_pgio's return).
# After: unmounted, the NFS client modules unloaded (none are at rest),
# the export and files removed, the audit.
set -u
X=/home/serviceadmin/snitm/kernel/linux/NFSD_TCP_WRITE_ZEROCOPY/xeu-rig; cd "$X" || exit 1
. ./common.sh > /dev/null 2>&1
R=$X/../FLAMEGRAPH/251-localio-bvec G=$L/local-251; mkdir -p $G
say() { echo "$(date +%T) $*"; }
E=/hs/nvme0/zc251 M=/mnt/zc251
umnt() { mountpoint -q $M && umount $M; true; }
unload() { for m in nfsv3 nfs; do lsmod | grep -q "^$m " && rmmod $m; done; true; }
arm() {	# arm P|A|B
	local d b
	case $1 in P) d=$L/nfs-251-H b=0 ;; A) d=$L/nfs-251-A b=1 ;; B) d=$L/nfs-251-H b=1 ;; esac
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
mkdir -p $E && chmod 777 $E && exportfs -o rw,sync,no_root_squash,insecure,no_subtree_check,fsid=9251 127.0.0.1:$E || exit 1
F="--directory=$M --direct=1 --group_reporting --output-format=json"
fio_sum() { python3 -c '
import json, sys
t = open(sys.argv[1]).read(); t = t[t.index("{"):]
j = json.loads(t)["jobs"][0]
print("error %d, read %.2f GiB %.2f GB/s, written %.2f GiB %.2f GB/s" % (j["error"], j["read"]["io_bytes"] / 2**30, j["read"]["bw_bytes"] / 1e9, j["write"]["io_bytes"] / 2**30, j["write"]["bw_bytes"] / 1e9))' $1 2>&1 | tail -1; }
warns() { dmesg | diff $G/dmesg.0 - | grep -c -i -E 'WARNING|BUG|Oops|Call Trace|hung|timed out'; }
# 1. integrity on B
arm B || { cleanup; exit 1; }
ok=1 k=0
for eng in "io_uring --fixedbufs=1" libaio; do
	for bs in 4k 256k 1m; do
		k=$((k + 1)); j=$G/verify-$k.json
		fio --name=v$bs --ioengine=$eng $F --rw=randwrite --bs=$bs --size=1g --numjobs=4 --iodepth=16 --verify=crc32c --verify_fatal=1 --do_verify=1 > $j 2> $j.err; rc=$?
		k=$((k + 1)); j2=$G/verify-$k.json
		fio --name=v$bs --ioengine=$eng $F --rw=randread --bs=$bs --size=1g --numjobs=4 --iodepth=16 --verify=crc32c --verify_fatal=1 --verify_only=1 > $j2 2> $j2.err; rc2=$?
		say "verify ${eng%% *} $bs: write+verify exit $rc ($(fio_sum $j)); read verify exit $rc2 ($(fio_sum $j2))"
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
for a in P A B B A P; do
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
say "local251 all done"
