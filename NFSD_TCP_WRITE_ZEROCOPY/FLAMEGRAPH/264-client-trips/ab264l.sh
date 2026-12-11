#!/bin/bash
# ab264l.sh: FLAMEGRAPH round 264, step 2, on tardis2 by loopback (Mike,
# 3 December: "only do so with loopback mount on tardis2.  I have yielded
# the 106 client to a coworker for the day").  What each of the client's
# trips a 4 KiB READ costs, measured by skipping it outright in a test
# build (trip-test.patch, nfs.direct_trip_test; never on the branch):
#   0   H259's code as it is (HEAD's fs/nfs)
#   1   T1: a NOWAIT direct I/O's first RPC leg run in the submitter
#   2   T2: a direct I/O pgio task's release run where it drops, not nfsiod
#   3   both
# One module load and one set of mounts; the arm is the parameter, which
# is read at each nfs_initiate_pgio(), switched between runs.
# The geometry, IOPS's own shrunk to one host: the eight drives' kept
# f-* files (6 x 512 MiB a drive), each drive exported to 127.0.0.0/8 and
# mounted from its own address (127.0.0.231 to .238, so each mount has its
# own nfs_client, as SRV_ALIAS=1 does), NFSv3, nconnect 4 (32 connections),
# LOCALIO off; fio 16 jobs (2 a mount) on CPUs 0-7 and 56-63, away from
# nfsd's 8-55, 4 KiB random READs, O_DIRECT, io_uring with registered
# buffers, iodepth 64.  nfsd at the rest setting (512 threads, pernode).
# The audit leaves 106 out (AUDIT_CLIENT=0): it is lent to a coworker.
# 1. The trips counted, each arm 10 s with trips264.bt (8 s window): the
#    arm must show its trip gone, or nothing after.
# 2. 0 1 2 3 3 2 1 0, 25 s each (5 s ramp), unprobed: IOPS, the whole
#    host's cycles a READ (client and server both: perf stat -a over 10 s
#    from the load's eighth second), and mpstat.
set -u
X=/home/serviceadmin/snitm/kernel/linux/NFSD_TCP_WRITE_ZEROCOPY/xeu-rig; cd "$X" || exit 1
. ./common.sh > /dev/null 2>&1
R=$X/../FLAMEGRAPH/264-client-trips G=$L/ab264l; mkdir -p $G
D=$L/nfs-264-T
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
[ -e $D/fs/nfs/nfs.ko ] || { say "no $D"; exit 1; }
dmesg > $G/dmesg.0
i=0
for d in $DATA_DRIVES; do
	i=$((i + 1))
	mountpoint -q /hs/nvme$d || { say "/hs/nvme$d is not mounted"; exit 1; }
	ls /hs/nvme$d/zcbudget/f-?.[0-5] > /dev/null 2>&1 || { say "/hs/nvme$d has no kept f-* files"; exit 1; }
	exportfs -o rw,sync,no_root_squash,insecure,no_subtree_check,fsid=9264$i 127.0.0.0/8:/hs/nvme$d/zcbudget || { cleanup; exit 1; }
done
modprobe -a nfs_dio nfs_acl || { cleanup; exit 1; }
insmod $D/fs/nfs/nfs.ko localio_enabled=N direct_read_batching=1 direct_write_batching=1 direct_trip_test=0 &&
	insmod $D/fs/nfs/nfsv3.ko || { cleanup; exit 1; }
i=0; FIO=$G/lo.fio
printf '[global]\nrw=randread\nbs=4k\nsize=512M\ntime_based\nruntime=%s\nramp_time=5\ndirect=1\nioengine=io_uring\nfixedbufs=1\niodepth=%s\nnumjobs=2\ngroup_reporting\ncpus_allowed=0-7,56-63\n' $RT $QD > $FIO
for d in $DATA_DRIVES; do
	i=$((i + 1)); mkdir -p /mnt/lo264-$i
	mount -t nfs -o vers=3,nolock,proto=tcp,sec=sys,nconnect=$NC,rsize=262144,wsize=262144 127.0.0.23$i:/hs/nvme$d/zcbudget /mnt/lo264-$i || { say "mount failed"; cleanup; exit 1; }
	p=a; [ $d -ge 4 ] && p=b
	printf '[m%s]\ndirectory=/mnt/lo264-%s\nfilename_format=f-%s.$jobnum\n' $i $i $p >> $FIO
done
say "nfs $(cat /sys/module/nfs/srcversion): direct_read_batching $(cat /sys/module/nfs/parameters/direct_read_batching), localio_enabled $(cat /sys/module/nfs/parameters/localio_enabled); 8 mounts, nconnect $NC, 16 jobs at iodepth $QD"
# The files are f-a.0..5 and f-b.0..5; numjobs=2 reads .0 and .1 of each mount.
iops() { python3 -c 'import json,sys; t=open(sys.argv[1]).read(); t=t[t.index("{"):]; j=json.loads(t)["jobs"]; print("%.3f" % (sum(x["read"]["iops"] for x in j) / 1e6))' $1 2>/dev/null; }
err() { python3 -c 'import json,sys; t=open(sys.argv[1]).read(); t=t[t.index("{"):]; print(sum(x["error"] for x in json.loads(t)["jobs"]))' $1 2>/dev/null; }
# 1. the trips counted
ok=1
for arm in 0 1 2 3; do
	echo $arm > /sys/module/nfs/parameters/direct_trip_test
	sed "s/^runtime=.*/runtime=14/" $FIO > $G/c.fio
	fio --output-format=json $G/c.fio > $G/c$arm.json 2>&1 & p=$!
	sleep 6
	bpftrace -q $R/trips264.bt > $G/c$arm.bt 2>&1
	wait $p
	read t s r q < <(awk '/^@rpc_run_task:/ {t=$2} /^@rpc_async_schedule:/ {s=$2} /^@rpc_async_release:/ {r=$2} /^@io_wq_submit_work:/ {q=$2} END {print t+0, s+0, r+0, q+0}' $G/c$arm.bt)
	say "count $arm: $(iops $G/c$arm.json) M IOPS probed, fio errors $(err $G/c$arm.json); a READ: rpciod rpc_async_schedule $(awk -v a=$s -v t=$t 'BEGIN {printf "%.2f", t ? a / t : 0}'), nfsiod rpc_async_release $(awk -v a=$r -v t=$t 'BEGIN {printf "%.2f", t ? a / t : 0}'), io-wq $(awk -v a=$q -v t=$t 'BEGIN {printf "%.3f", t ? a / t : 0}') ($t tasks)"
	[ "$(err $G/c$arm.json)" = 0 ] || ok=0
	case $arm in
	1|3) awk -v a=$s -v t=$t 'BEGIN {exit !(t > 0 && a / t < 1.5)}' || { say "arm $arm: the first leg still on rpciod"; ok=0; } ;;&
	2|3) awk -v a=$r -v t=$t 'BEGIN {exit !(t > 0 && a / t < 0.1)}' || { say "arm $arm: the release still on nfsiod"; ok=0; } ;;
	esac
done
say "new kernel warnings: $(warns)"
[ "$(warns)" = 0 ] || ok=0
[ $ok = 1 ] || { say "the counts failed: no A/B"; echo 0 > /sys/module/nfs/parameters/direct_trip_test; cleanup; exit 1; }
# 2. the A/B
n=0
for arm in 0 1 2 3 3 2 1 0; do
	n=$((n + 1)); echo $arm > /sys/module/nfs/parameters/direct_trip_test
	sleep 10
	fio --output-format=json $FIO > $G/$n-$arm.json 2>&1 & p=$!
	sleep 8
	perf stat -a -x, -e cycles -o $G/$n-$arm.stat -- sleep 10 > /dev/null 2>&1 &
	mpstat -P ALL 10 1 > $G/$n-$arm.mpstat 2>&1
	wait
	cyc=$(awk -F, '$3 == "cycles" {print $1}' $G/$n-$arm.stat)
	m=$(iops $G/$n-$arm.json)
	say "run $n arm $arm: $m M IOPS, fio errors $(err $G/$n-$arm.json), $(awk -v c=${cyc:-0} -v m=${m:-1} 'BEGIN {printf "%.2f k cycles a READ (whole host)", c / 10 / (m * 1e6) / 1e3}'), busy $(awk '$1 == "Average:" && $2 == "all" {printf "%.1f%%", 100 - $NF}' $G/$n-$arm.mpstat), fio CPUs $(awk '$1 == "Average:" && $2 ~ /^[0-9]+$/ && ($2 < 8 || $2 > 55) {s += 100 - $NF; k++} END {printf "%.0f%%", s / k}' $G/$n-$arm.mpstat)"
done
echo 0 > /sys/module/nfs/parameters/direct_trip_test
say "new kernel warnings: $(warns)"
cleanup
say "ab264l all done"
