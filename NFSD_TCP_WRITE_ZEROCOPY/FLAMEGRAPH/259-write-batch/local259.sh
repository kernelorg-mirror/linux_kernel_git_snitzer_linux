#!/bin/bash
# local259.sh: FLAMEGRAPH round 259, an O_DIRECT WRITE's pages batched
# into one header over RPC (313782f85c03b, nfs.direct_write_batching),
# on tardis2 by RPC to its own export at 127.0.0.1, LOCALIO off
# (nfs.localio_enabled=N), wsize 256 KiB as the rig's mounts:
#   P  /var/tmp/zc-run-logs/nfs-259-W, direct_write_batching=0
#   B  the same, direct_write_batching=1
#   F  /var/tmp/zc-run-logs/nfs-259-F (a test build: force-resend.patch,
#      every COMMIT's verifier differs), direct_write_batching=1 and
#      direct_commit_force_resend=1: every UNSTABLE WRITE is sent again
# 1. Integrity on B: fio crc32c writes on io_uring with fixedbufs (a
#    bvec) and on libaio (user memory, pinned), 4 KiB, 256 KiB, 1 MiB and
#    8 MiB, the page cache dropped, read back verified; the batches
#    counted (nfs_pgio_header_from_pages) and the WRITEs' bytes by
#    stability (nfs:nfs_initiate_write).  Then odirect259.py (WRITEs)
#    and odirect250.py (READs).
# 2. The resend, on F: the same writes at 1 MiB and 8 MiB (each I/O
#    several UNSTABLE WRITEs), read back verified, and odirect259.py:
#    the bytes sent again FILE_SYNC must be all the bytes first sent
#    UNSTABLE, and the reschedules are counted.
# 3. P B B P: 8 MiB O_DIRECT writes on libaio (the WRITE pass's engine
#    and size), cycles a MiB of the whole host (client and nfsd both).
# Nothing after a step that fails.
set -u
X=/home/serviceadmin/snitm/kernel/linux/NFSD_TCP_WRITE_ZEROCOPY/xeu-rig; cd "$X" || exit 1
. ./common.sh > /dev/null 2>&1
R=$X/../FLAMEGRAPH/259-write-batch G=$L/local-259; mkdir -p $G
say() { echo "$(date +%T) $*"; }
E=/hs/nvme0/zc259 M=/mnt/zc259
umnt() { mountpoint -q $M && umount $M; true; }
unload() { for m in nfsv3 nfs; do lsmod | grep -q "^$m " && rmmod $m; done; true; }
arm() {	# arm P|B|F
	local d=$L/nfs-259-W b=1 f=
	case $1 in P) b=0 ;; F) d=$L/nfs-259-F f="direct_commit_force_resend=1" ;; esac
	umnt; unload
	modprobe -a nfs_dio nfs_acl || return 1
	insmod $d/fs/nfs/nfs.ko localio_enabled=N direct_write_batching=$b $f || return 1
	insmod $d/fs/nfs/nfsv3.ko || return 1
	mkdir -p $M && mount -t nfs -o vers=3,nolock,proto=tcp,sec=sys,wsize=262144 127.0.0.1:$E $M || { say "mount failed"; return 1; }
	say "arm $1: nfs $(cat /sys/module/nfs/srcversion), direct_write_batching $(cat /sys/module/nfs/parameters/direct_write_batching), force_resend $(cat /sys/module/nfs/parameters/direct_commit_force_resend 2>/dev/null || echo -), localio_enabled $(cat /sys/module/nfs/parameters/localio_enabled), wsize $(grep " $M " /proc/mounts | grep -o 'wsize=[0-9]*')"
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
mkdir -p $E && chmod 777 $E && exportfs -o rw,sync,no_root_squash,insecure,no_subtree_check,fsid=9259 127.0.0.1:$E || exit 1
F="--directory=$M --direct=1 --group_reporting --output-format=json"
fio_sum() { python3 -c '
import json, sys
t = open(sys.argv[1]).read(); t = t[t.index("{"):]
j = json.loads(t)["jobs"][0]
print("error %d, read %.2f GiB, written %.2f GiB %.2f GB/s" % (j["error"], j["read"]["io_bytes"] / 2**30, j["write"]["io_bytes"] / 2**30, j["write"]["bw_bytes"] / 1e9))' $1 2>&1 | tail -1; }
warns() { dmesg | diff $G/dmesg.0 - | grep -c -i -E 'WARNING|BUG|Oops|Call Trace|hung|timed out'; }
BT='kprobe:nfs_pgio_header_from_pages { @batches = count(); }
tracepoint:nfs:nfs_initiate_write { @bytes[args->stable] = sum(args->count); @writes[args->stable] = count(); }
kprobe:nfs_direct_write_reschedule { @resched = count(); }'
bt_sum() { awk '/^@batches:/ {b=$2} /^@resched:/ {r=$2} /^@bytes\[0\]:/ {u=$2} /^@bytes\[2\]:/ {s=$2} /^@writes\[0\]:/ {nu=$2} /^@writes\[2\]:/ {ns=$2}
	END {printf "batched headers %d; UNSTABLE %d WRITEs %.3f GiB, FILE_SYNC %d WRITEs %.3f GiB; reschedules %d", b, nu, u / 2^30, ns, s / 2^30, r}' $1; }
verify() {	# verify <tag> <engine> <bs> <size a job>: write+verify, then read verify
	local tag=$1 eng=$2 bs=$3 sz=$4 j=$G/$1.json rc rc2 bt
	timeout 600 bpftrace -q -e "$BT" > $G/$tag.bt 2>&1 & bt=$!
	sleep 3
	fio --name=v$bs --ioengine=$eng $F --rw=randwrite --bs=$bs --size=$sz --numjobs=4 --iodepth=16 --verify=crc32c --verify_fatal=1 --do_verify=0 > $j 2> $j.err; rc=$?
	kill -INT $bt 2>/dev/null; wait $bt 2>/dev/null
	sync; echo 3 > /proc/sys/vm/drop_caches
	fio --name=v$bs --ioengine=$eng $F --rw=randread --bs=$bs --size=$sz --numjobs=4 --iodepth=16 --verify=crc32c --verify_fatal=1 --verify_only=1 > $j.r 2> $j.r.err; rc2=$?
	say "$tag ${eng%% *} $bs: write exit $rc ($(fio_sum $j)); read verify exit $rc2 ($(fio_sum $j.r)); $(bt_sum $G/$tag.bt)"
	rm -f $M/v$bs.*
	[ $rc = 0 ] && [ $rc2 = 0 ]
}
odir() {	# odir <tag>
	local o1 o2
	o1=$(python3 $R/odirect259.py $M 2>&1 | tail -2 | tr '\n' ' ')
	o2=$(python3 $R/../250-nfs-page-batch/odirect250.py $M 2>&1 | tail -2 | tr '\n' ' ')
	say "$1 $o1| $o2"
	[[ "$o1" == *"; 0 bad"* ]] && [[ "$o2" == *", 0 mismatched"* ]]
}
ok=1
# 1. integrity on B
arm B || { cleanup; exit 1; }
for eng in "io_uring --fixedbufs=1" libaio; do
	for bs in 4k 256k 1m 8m; do
		case $bs in 4k) sz=256m ;; 8m) sz=2g ;; *) sz=1g ;; esac
		verify B-${eng%% *}-$bs "$eng" $bs $sz || ok=0
	done
done
odir B || ok=0
say "new kernel warnings: $(warns)"
[ "$(warns)" = 0 ] || ok=0
[ $ok = 1 ] || { say "integrity on B failed: nothing more"; cleanup; exit 1; }
# 2. the resend, on F
arm F || { cleanup; exit 1; }
for eng in "io_uring --fixedbufs=1" libaio; do
	for bs in 1m 8m; do
		verify F-${eng%% *}-$bs "$eng" $bs 1g || ok=0
		awk '/^@bytes\[0\]:/ {u=$2} /^@bytes\[2\]:/ {s=$2} END {exit !(u > 0 && u == s)}' $G/F-${eng%% *}-$bs.bt ||
			{ say "F ${eng%% *} $bs: the bytes sent again FILE_SYNC are not those sent UNSTABLE"; ok=0; }
	done
done
odir F || ok=0
say "new kernel warnings: $(warns)"
[ "$(warns)" = 0 ] || ok=0
[ $ok = 1 ] || { say "the resend on F failed: no A/B"; cleanup; exit 1; }
# 3. P B B P
fio --name=fill --ioengine=libaio $F --rw=write --bs=8m --size=4g --numjobs=8 --iodepth=4 > $G/fill.json 2>&1
n=0
for a in P B B P; do
	n=$((n + 1)); arm $a || break
	j=$G/$n-$a.json
	fio --name=fill --ioengine=libaio $F --rw=write --bs=8m --size=4g --numjobs=8 --iodepth=4 --time_based --runtime=20 > $j 2>&1 & p=$!
	sleep 6
	perf stat -a -x, -e cycles -o $G/$n-$a.stat -- sleep 10 > /dev/null 2>&1 & q=$!
	timeout 8 bpftrace -q -e 'kprobe:nfs_pgio_header_from_pages { @batches = count(); } tracepoint:nfs:nfs_initiate_write { @writes = count(); } interval:s:5 { exit(); }' > $G/$n-$a.bt 2>&1
	wait $p $q
	cyc=$(awk -F, '$3 == "cycles" {print $1}' $G/$n-$a.stat)
	bw=$(python3 -c 'import json,sys; t=open(sys.argv[1]).read(); t=t[t.index("{"):]; j=json.loads(t)["jobs"][0]; print(j["write"]["bw_bytes"])' $j 2>/dev/null)
	say "$a write: $(awk -v b=${bw:-0} 'BEGIN {printf "%.2f GB/s", b / 1e9}'), $(awk -v c=${cyc:-0} -v b=${bw:-1} 'BEGIN {printf "%.0f k cycles a MiB", c / 10 / (b / 1048576) / 1e3}'); in 5 s $(awk '/^@writes:/ {print $2}' $G/$n-$a.bt) WRITEs, $(awk '/^@batches:/ {print $2}' $G/$n-$a.bt) batched"
done
say "new kernel warnings: $(warns)"
cleanup
say "local259 all done"
