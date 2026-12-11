#!/bin/bash
# refuse255.sh: FLAMEGRAPH round 255, a batched NOWAIT READ refused when
# it is issued.  nowait255.sh's integrity runs saw no refusal: dropping
# the caches is not enough to make XFS refuse a NOWAIT direct read.  XFS
# refuses one (-EAGAIN) over a range with dirty page cache, which it would
# have to write back first.  So: the N build loaded as nowait255.sh's, fio
# writes and verifies files over LOCALIO (256 KiB and 1 MiB, libaio), then
# each file is rewritten with its own bytes through tardis2's page cache
# (dd, buffered, conv=notrunc), dirtying it without changing it, and the
# files are read back and checked by fio on io_uring with fixedbufs at
# once: the NOWAIT reads over dirty ranges are refused at issue, the READ
# ends with -EAGAIN, and io_uring retries it from io-wq, which writes the
# range back first.  bpftrace counts the batched headers and the refusals.
set -u
X=/home/serviceadmin/snitm/kernel/linux/NFSD_TCP_WRITE_ZEROCOPY/xeu-rig; cd "$X" || exit 1
. ./common.sh > /dev/null 2>&1
G=$L/refuse-255; mkdir -p $G
say() { echo "$(date +%T) $*"; }
E=/hs/nvme0/zc255r M=/mnt/zc255r D=$L/nfs-255-N
grep -q ' nfs ' /proc/mounts && { say "tardis2 has an NFS mount: stop"; exit 1; }
umnt() { mountpoint -q $M && umount $M; true; }
cleanup() {
	umnt; for m in nfsv3 nfs; do lsmod | grep -q "^$m " && rmmod $m; done
	exportfs -u 127.0.0.1:$E 2>/dev/null; rm -rf $E; rmdir $M 2>/dev/null
	say "after: NFS client modules loaded: $(lsmod | grep -c -E '^(nfs|nfsv3) '); $(./settled.sh audit rest 2>&1 | tail -1)"
}
dmesg > $G/dmesg.0
mkdir -p $E && chmod 777 $E && exportfs -o rw,sync,no_root_squash,insecure,no_subtree_check,fsid=9256 127.0.0.1:$E || exit 1
modprobe -a nfs_dio nfs_acl && insmod $D/fs/nfs/nfs.ko localio_direct_request_batching=1 && insmod $D/fs/nfs/nfsv3.ko &&
	mkdir -p $M && mount -t nfs -o vers=3,nolock,proto=tcp,sec=sys 127.0.0.1:$E $M || { say "load or mount failed"; cleanup; exit 1; }
say "nfs $(cat /sys/module/nfs/srcversion), localio_direct_request_batching $(cat /sys/module/nfs/parameters/localio_direct_request_batching)"
F="--directory=$M --direct=1 --group_reporting --output-format=json --verify=crc32c --verify_fatal=1"
ok=1
for bs in 256k 1m; do
	fio --name=r$bs --ioengine=libaio $F --rw=write --bs=$bs --size=1g --numjobs=4 --iodepth=16 --do_verify=1 > $G/w-$bs.json 2> $G/w-$bs.err || ok=0
	for f in $E/r$bs.*; do dd if=$f of=$f bs=1M conv=notrunc status=none; done
	dirty=$(awk '/^Dirty:/ {print $2}' /proc/meminfo)
	timeout 60 bpftrace -q -e 'kretprobe:nfs_local_direct_pgio /retval > 0/ { @batched = count(); } kretprobe:nfs_local_doio /(int64)retval == -11/ { @refused = count(); }' > $G/r-$bs.bt 2>&1 & bt=$!
	sleep 2
	fio --name=r$bs --ioengine=io_uring --fixedbufs=1 $F --rw=read --bs=$bs --size=1g --numjobs=4 --iodepth=16 --verify_only=1 > $G/r-$bs.json 2> $G/r-$bs.err; rc=$?
	kill -INT $bt 2>/dev/null; wait $bt 2>/dev/null
	[ $rc = 0 ] || ok=0
	say "$bs: write+verify $(grep -c . $G/w-$bs.err) err lines; dirty before the read $dirty kB; read verify exit $rc, $(python3 -c 'import json,sys; t=open(sys.argv[1]).read(); t=t[t.index("{"):]; j=json.loads(t)["jobs"][0]; print("error %d, read %.2f GiB" % (j["error"], j["read"]["io_bytes"]/2**30))' $G/r-$bs.json); batched $(awk '/^@batched:/ {print $2}' $G/r-$bs.bt), refused $(awk '/^@refused:/ {print $2}' $G/r-$bs.bt)"
done
say "new kernel warnings: $(dmesg | diff $G/dmesg.0 - | grep -c -i -E 'WARNING|BUG|Oops|Call Trace|hung|timed out')"
[ $ok = 1 ] && say "refuse255 PASS" || say "refuse255 FAIL"
cleanup
say "refuse255 all done"
