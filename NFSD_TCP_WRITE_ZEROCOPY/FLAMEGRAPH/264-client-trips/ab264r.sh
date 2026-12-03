#!/bin/bash
# ab264r.sh: FLAMEGRAPH round 264, step 3's rate, on tardis2 by loopback:
# the real change against H259's code, in ab264l.sh's geometry (the eight
# drives' kept f-* files, each mounted from its own 127.0.0.23x, NFSv3,
# nconnect 4, LOCALIO off, fio 16 jobs on CPUs 0-7 and 56-63, 4 KiB
# random READs on io_uring with registered buffers, iodepth 64).
#   P  /var/tmp/zc-run-logs/nfs-259-W  (nfs 1CE3, H259's source)
#   R  /var/tmp/zc-run-logs/nfs-264-R2 (nfs C961: 36cec58f5e8ea and
#      44253fd35898c, an O_DIRECT READ released where its reply is handled)
# Each arm is a module load and its own mounts.
# 1. The trips counted on each, 8 s with trips264.bt: R must show the
#    nfsiod release gone, or nothing after.
# 2. P R R P R P P R, 25 s each (5 s ramp), unprobed: IOPS, the whole
#    host's cycles a READ, mpstat.
# The audit leaves 106 out (AUDIT_CLIENT=0): it is lent to a coworker.
set -u
X=/home/serviceadmin/snitm/kernel/linux/NFSD_TCP_WRITE_ZEROCOPY/xeu-rig; cd "$X" || exit 1
. ./common.sh > /dev/null 2>&1
R=$X/../FLAMEGRAPH/264-client-trips G=$L/ab264r; mkdir -p $G
say() { echo "$(date +%T) $*"; }
NC=${NC:-4} QD=${QD:-64} RT=${RT:-25}
umnt() { local i; for i in 1 2 3 4 5 6 7 8; do mountpoint -q /mnt/lo264-$i && umount /mnt/lo264-$i; done; true; }
cleanup() {
	umnt
	for m in nfsv3 nfs; do lsmod | grep -q "^$m " && rmmod $m; done
	local i=0
	for d in $DATA_DRIVES; do i=$((i + 1)); exportfs -u 127.0.0.0/8:/hs/nvme$d/zcbudget 2>/dev/null; rmdir /mnt/lo264-$i 2>/dev/null; done
	say "after: NFS client modules loaded: $(lsmod | grep -c -E '^(nfs|nfsv3) '); $(AUDIT_CLIENT=0 ./settled.sh audit rest 2>&1 | tail -1)"
}
warns() { dmesg | diff $G/dmesg.0 - | grep -c -i -E 'WARNING|BUG|Oops|Call Trace|hung|timed out'; }
[ "$(cat /sys/kernel/kexec_crash_loaded)" = 1 ] || { say "kdump not armed"; exit 1; }
grep -q ' nfs ' /proc/mounts && { say "tardis2 has an NFS mount: stop"; exit 1; }
[ "$(ss -Htn state established '( sport = :2049 )' | wc -l)" = 0 ] || { say "nfsd has connections: stop"; exit 1; }
a=$(AUDIT_CLIENT=0 ./settled.sh audit rest 2>&1 | tail -1); say "before: $a"
[[ "$a" == *"the settled setting"* ]] || exit 1
dmesg > $G/dmesg.0
i=0
for d in $DATA_DRIVES; do
	i=$((i + 1))
	mountpoint -q /hs/nvme$d || { say "/hs/nvme$d is not mounted"; exit 1; }
	ls /hs/nvme$d/zcbudget/f-?.[0-5] > /dev/null 2>&1 || { say "/hs/nvme$d has no kept f-* files"; exit 1; }
	exportfs -o rw,sync,no_root_squash,insecure,no_subtree_check,fsid=9264$i 127.0.0.0/8:/hs/nvme$d/zcbudget || { cleanup; exit 1; }
done
FIO=$G/lo.fio
arm() {	# arm P|R
	local d=$L/nfs-259-W i=0 p; [ $1 = R ] && d=$L/nfs-264-R2
	umnt; for m in nfsv3 nfs; do lsmod | grep -q "^$m " && rmmod $m; done
	modprobe -a nfs_dio nfs_acl || return 1
	insmod $d/fs/nfs/nfs.ko localio_enabled=N direct_read_batching=1 direct_write_batching=1 && insmod $d/fs/nfs/nfsv3.ko || return 1
	printf '[global]\nrw=randread\nbs=4k\nsize=512M\ntime_based\nruntime=%s\nramp_time=5\ndirect=1\nioengine=io_uring\nfixedbufs=1\niodepth=%s\nnumjobs=2\ngroup_reporting\ncpus_allowed=0-7,56-63\n' $RT $QD > $FIO
	for d in $DATA_DRIVES; do
		i=$((i + 1)); mkdir -p /mnt/lo264-$i
		mount -t nfs -o vers=3,nolock,proto=tcp,sec=sys,nconnect=$NC,rsize=262144,wsize=262144 127.0.0.23$i:/hs/nvme$d/zcbudget /mnt/lo264-$i || { say "mount failed"; return 1; }
		p=a; [ $d -ge 4 ] && p=b
		printf '[m%s]\ndirectory=/mnt/lo264-%s\nfilename_format=f-%s.$jobnum\n' $i $i $p >> $FIO
	done
	ARM=$1 SRC=$(cat /sys/module/nfs/srcversion)
}
# The files are f-a.0..5 and f-b.0..5; numjobs=2 reads .0 and .1 of each mount.
iops() { python3 -c 'import json,sys; t=open(sys.argv[1]).read(); t=t[t.index("{"):]; j=json.loads(t)["jobs"]; print("%.3f" % (sum(x["read"]["iops"] for x in j) / 1e6))' $1 2>/dev/null; }
err() { python3 -c 'import json,sys; t=open(sys.argv[1]).read(); t=t[t.index("{"):]; print(sum(x["error"] for x in json.loads(t)["jobs"]))' $1 2>/dev/null; }
# 1. the trips counted
ok=1
for arm in P R; do
	arm $arm || { cleanup; exit 1; }
	sed "s/^runtime=.*/runtime=14/" $FIO > $G/c.fio
	fio --output-format=json $G/c.fio > $G/c$arm.json 2>&1 & p=$!
	sleep 6
	bpftrace -q $R/trips264.bt > $G/c$arm.bt 2>&1
	wait $p
	read t s r q < <(awk '/^@rpc_run_task:/ {t=$2} /^@rpc_async_schedule:/ {s=$2} /^@rpc_async_release:/ {r=$2} /^@io_wq_submit_work:/ {q=$2} END {print t+0, s+0, r+0, q+0}' $G/c$arm.bt)
	say "count $arm (nfs ${SRC:0:4}): $(iops $G/c$arm.json) M IOPS probed, fio errors $(err $G/c$arm.json); a READ: rpciod rpc_async_schedule $(awk -v a=$s -v t=$t 'BEGIN {printf "%.2f", t ? a / t : 0}'), nfsiod rpc_async_release $(awk -v a=$r -v t=$t 'BEGIN {printf "%.2f", t ? a / t : 0}'), io-wq $(awk -v a=$q -v t=$t 'BEGIN {printf "%.3f", t ? a / t : 0}') ($t tasks)"
	[ "$(err $G/c$arm.json)" = 0 ] || ok=0
	[ $arm = R ] && { awk -v a=$r -v t=$t 'BEGIN {exit !(t > 0 && a / t < 0.1)}' || { say "R: the release still on nfsiod"; ok=0; }; }
done
say "new kernel warnings: $(warns)"
[ "$(warns)" = 0 ] || ok=0
[ $ok = 1 ] || { say "the counts failed: no A/B"; cleanup; exit 1; }
# 2. the A/B
n=0
for arm in P R R P R P P R; do
	n=$((n + 1)); arm $arm || break
	sleep 8
	fio --output-format=json $FIO > $G/$n-$arm.json 2>&1 & p=$!
	sleep 8
	perf stat -a -x, -e cycles -o $G/$n-$arm.stat -- sleep 10 > /dev/null 2>&1 &
	mpstat -P ALL 10 1 > $G/$n-$arm.mpstat 2>&1
	wait
	cyc=$(awk -F, '$3 == "cycles" {print $1}' $G/$n-$arm.stat)
	m=$(iops $G/$n-$arm.json)
	say "run $n $arm (nfs ${SRC:0:4}): $m M IOPS, fio errors $(err $G/$n-$arm.json), $(awk -v c=${cyc:-0} -v m=${m:-1} 'BEGIN {printf "%.2f k cycles a READ (whole host)", c / 10 / (m * 1e6) / 1e3}'), busy $(awk '$1 == "Average:" && $2 == "all" {printf "%.1f%%", 100 - $NF}' $G/$n-$arm.mpstat), fio CPUs $(awk '$1 == "Average:" && $2 ~ /^[0-9]+$/ && ($2 < 8 || $2 > 55) {s += 100 - $NF; k++} END {printf "%.0f%%", s / k}' $G/$n-$arm.mpstat)"
done
say "new kernel warnings: $(warns)"
cleanup
say "ab264r all done"
