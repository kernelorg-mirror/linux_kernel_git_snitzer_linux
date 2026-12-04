#!/bin/bash
# ff265.sh: FLAMEGRAPH round 265 on tardis2 by loopback (Mike, 3 December:
# "yes, build nfsd with flexfiles and test it on loopback").  A pNFS
# flexfiles mount of tardis2's own nfsd, knfsd its own NFSv3 data server.
#
# The server, for this run only:
#   nfsd /var/tmp/zc-run-logs/nfsd-265-ff/nfsd/nfsd.ko (558's own source,
#   built with CONFIG_NFSD_FLEXFILELAYOUT, which 558's config lacks)
#   loaded in place of 558's own, NFSv4 served (the v3-only drop-in moved
#   aside; settled.sh apply with EXP_NFSD_V4=on), /hs/nvme0/zc265 exported
#   to 127.0.0.1 with pnfs.  After it, all of that undone: 558's own nfsd,
#   NFSv3 only, settled.sh apply, the audit the settled setting.
# The client: the modules of /var/tmp/zc-run-logs/nfs-265-F (016ddafa7e7eb,
# F) or nfs-259-W (H259, P: neither round 264 nor 265), NFSv4.2,
# LOCALIO off, both batching switches on, flexfiles' own module from the
# same build.  XFS on NVMe also offers the SCSI layout, which the client
# prefers: /etc/modprobe.d/zc265-noblock.conf keeps blocklayoutdriver
# from loading for the run, and is removed after it.
# 1. F: the layout seen in use (flexfiles in mountstats, READs to the DS
#    counted), then 4 KiB and 256 KiB files written with crc32c and read
#    back verified on io_uring with registered buffers, io_uring, libaio
#    and psync, probed: where each READ's completion ran, how many DS
#    READs were released in place and how many left to nfsiod by a put
#    that would have been last, whether the in-place release ever slept,
#    and that no last put of an open context, a DS client, a device node
#    or a layout segment ran in a release on an RPC worker.
# 2. F: readers killed with RPCs in flight, 80 times, probed the same.
# 3. P and F: the trips counted (trips264.bt) on 4 KiB random READs, then
#    P F F P, 20 s each: IOPS and the whole host's cycles a READ.
# Nothing after a step that fails.  The audit leaves 106 out.
set -u
X=/home/serviceadmin/snitm/kernel/linux/NFSD_TCP_WRITE_ZEROCOPY/xeu-rig; cd "$X" || exit 1
. ./common.sh > /dev/null 2>&1
R=$X/../FLAMEGRAPH/265-flexfiles-release T264=$X/../FLAMEGRAPH/264-client-trips G=$L/ff265; mkdir -p $G
NFSD_KO=$L/nfsd-265-ff/nfsd/nfsd.ko
# swap-sunrpc.sh swaps nfsd (its mounts and namespaces handled), and the
# sunrpc with it: given the one already running, FEAD (AGENTS.md).
FEAD=$L/sunrpc-241-prefetch/sunrpc/sunrpc.ko
C=/etc/nfs.conf.d/zc-nfsv3-only.conf NOBLK=/etc/modprobe.d/zc265-noblock.conf
E=/hs/nvme0/zc265 M=/mnt/zc265
say() { echo "$(date +%T) $*"; }
warns() { dmesg | diff $G/dmesg.0 - | grep -c -i -E 'WARNING|BUG|Oops|Call Trace|hung|timed out|blocked for'; }
umnt() { mountpoint -q $M || return 0; local t0=$(date +%s.%N); timeout 120 umount $M; local rc=$?; say "umount: exit $rc in $(awk -v a=$t0 -v b=$(date +%s.%N) 'BEGIN {printf "%.1f", b - a}') s"; return $rc; }
unload() { for m in nfs_layout_flexfiles nfsv4 nfsidmap nfsv3 nfs; do lsmod | grep -q "^$m " && rmmod $m; done; true; }
arm() {	# arm F|P
	local d=$L/nfs-265-F; [ $1 = P ] && d=$L/nfs-259-W
	umnt || return 1; unload
	modprobe -a nfs_dio nfs_acl dns_resolver || return 1
	insmod $d/fs/nfs/nfs.ko localio_enabled=N direct_read_batching=1 direct_write_batching=1 &&
		insmod $d/fs/nfs/nfsv3.ko && insmod $d/fs/nfs/nfsidmap.ko && insmod $d/fs/nfs/nfsv4.ko &&
		insmod $d/fs/nfs/flexfilelayout/nfs_layout_flexfiles.ko || { say "client modules did not load"; return 1; }
	mkdir -p $M && mount -t nfs -o vers=4.2,proto=tcp,sec=sys,rsize=262144,wsize=262144 127.0.0.1:$E $M || { say "mount failed"; return 1; }
	ARM=$1 SRC="nfs $(cut -c1-4 /sys/module/nfs/srcversion), flexfiles $(cut -c1-4 /sys/module/nfs_layout_flexfiles/srcversion)"
	say "arm $1: $SRC, NFSv4.2, localio_enabled $(cat /sys/module/nfs/parameters/localio_enabled)"
}
server_back() {
	[ -e $C.round265 ] && mv $C.round265 $C
	rm -f $NOBLK
	if [ -e /lib/modules/$(uname -r)/updates/nfsd.ko ]; then
		SUNRPC_KO=$FEAD NFSD_KO=none ./swap-sunrpc.sh > $G/swap-back.txt 2>&1
		say "swap back: $(tail -2 $G/swap-back.txt | paste -sd ' ')"
	fi
	systemctl is-active -q nfs-server || systemctl start nfs-server
	AUDIT_CLIENT=0 ./settled.sh apply > $G/apply-back.txt 2>&1
	say "server back: nfsd $(cat /sys/module/nfsd/srcversion 2>/dev/null) (558's own $(modinfo -F srcversion nfsd)), serves $(cat /proc/fs/nfsd/versions); drop-in $([ -s $C ] && echo there || echo MISSING); $(tail -1 $G/apply-back.txt)"
}
cleanup() {
	umnt; unload
	exportfs -u 127.0.0.1:$E 2>/dev/null; rm -rf $E; rmdir $M 2>/dev/null
	server_back
	say "after: NFS client modules loaded: $(lsmod | grep -c -E '^(nfs|nfsv3|nfsv4|nfs_layout_flexfiles) ')"
}
F="--directory=$M --direct=1 --group_reporting --output-format=json --numjobs=4"
fio_err() { python3 -c 'import json,sys; t=open(sys.argv[1]).read(); t=t[t.index("{"):]; j=json.loads(t)["jobs"][0]; print("error %d, %.2f GiB" % (j["error"], (j["read"]["io_bytes"] + j["write"]["io_bytes"]) / 2**30))' $1 2>&1 | tail -1; }
iops() { python3 -c 'import json,sys; t=open(sys.argv[1]).read(); t=t[t.index("{"):]; j=json.loads(t)["jobs"]; print("%.3f" % (sum(x["read"]["iops"] for x in j) / 1e6))' $1 2>/dev/null; }
# The probes: bit 14 is NFS_IOHDR_RELEASE_IN_PLACE (include/linux/nfs_xdr.h).
cat > $G/p.bt <<'EOF'
fentry:nfs_layout_flexfiles:ff_layout_read_release {
	$h = (struct nfs_pgio_header *)args.data;
	if ($h->flags & (1 << 14)) { @in[tid] = 1; @in_place = count(); } else { @released_nfsiod_path = count(); }
}
fexit:nfs_layout_flexfiles:ff_layout_read_release { delete(@in[tid]); }
kprobe:ff_layout_read_release_work { @left_to_nfsiod = count(); }
kprobe:ff_layout_read_pagelist { @ds_reads = count(); }
tracepoint:sched:sched_switch /@in[tid] && args.prev_state != 0/ { @slept[kstack(12)] = count(); }
kprobe:nfs_direct_read_completion { @where[kstack(20)] = count(); @reads = count(); }
kprobe:nfs_sb_deactive, kprobe:nfs_free_client, kprobe:nfs4_ff_layout_free_deviceid, kprobe:ff_layout_free_lseg { @last[func, kstack(20)] = count(); }
EOF
sum() { python3 - $1 <<'EOF'
import re, sys
t = open(sys.argv[1]).read()
def scalar(n):
    m = re.search(r'^@%s: (\d+)' % n, t, re.M); return int(m.group(1)) if m else 0
def maps(n):
    return [(k, int(c)) for k, c in re.findall(r'^@%s\[(.*?)\]: (\d+)' % n, t, re.M | re.S)]
w = {}
for k, c in maps('where'):
    if 'ff_layout_read_release_work' in k: cl = 'nfsiod (left by a last put)'
    elif 'rpc_async_release' in k: cl = 'nfsiod'
    elif re.search(r'irq|softirq', k): cl = 'IRQ'
    elif 'rpc_async_schedule' in k: cl = 'RPC worker'
    elif 'rpc_put_task_async' in k or 'nfs_initiate_pgio' in k: cl = 'submitter'
    else: cl = 'OTHER'
    w[cl] = w.get(cl, 0) + c
bad_last = 0; last = {}
for k, c in maps('last'):
    fn = k.split(',')[0].strip()
    in_rel = 'ff_layout_read_release' in k or 'nfs_pgio_direct_read_release' in k
    on_worker = ('rpc_async_schedule' in k or '__rpc_execute' in k) and 'rpc_async_release' not in k and 'ff_layout_read_release_work' not in k
    if in_rel and on_worker: cl = fn + ' UNDER AN RPC WORKER'; bad_last += c
    elif 'ff_layout_read_release_work' in k or 'rpc_async_release' in k or 'nfs_free_open_context_work' in k: cl = fn + ' on nfsiod'
    else: cl = fn + ' elsewhere'
    last[cl] = last.get(cl, 0) + c
slept = sum(c for k, c in maps('slept') if 'preempt_schedule' not in k)
print("DS READs sent %d; READ completions %d: %s; DS READs released in place %d (of which left to nfsiod by a last put %d), by the nfsiod path %d; slept in place %d; last puts: %s" % (
    scalar('ds_reads'), scalar('reads'), ', '.join('%s %d' % x for x in sorted(w.items())) or '-',
    scalar('in_place'), scalar('left_to_nfsiod'), scalar('released_nfsiod_path'), slept,
    ', '.join('%s %d' % x for x in sorted(last.items())) or 'none'))
bad = w.get('IRQ', 0) + w.get('OTHER', 0) + slept + bad_last
if not scalar('reads') or not scalar('ds_reads'): print("NO DS READ SEEN: the layout was not used, or the probes did not attach"); bad = 1
sys.exit(1 if bad else 0)
EOF
}
probe_on() { timeout 900 bpftrace -q $G/p.bt > $1 2>&1 & BTP=$!; sleep 5; }
probe_off() { kill -INT $BTP 2>/dev/null; wait $BTP 2>/dev/null; }
wr() {	# wr <bs> <size a job>
	fio --name=v$1 --ioengine=libaio $F --rw=write --bs=$1 --size=$2 --iodepth=16 --verify=crc32c --do_verify=0 > $G/w$1.json 2> $G/w$1.err || { say "write $1 failed: $(tail -1 $G/w$1.err)"; return 1; }
	sync
}
rd() {	# rd <bs> <size a job>
	local bs=$1 sz=$2 eng rc s src o ok=1
	for eng in "io_uring --fixedbufs=1" io_uring libaio psync; do
		o=$G/F-$bs-$(tr -d ' =-' <<< "$eng")
		echo 3 > /proc/sys/vm/drop_caches
		probe_on $o.bt
		fio --name=v$bs --ioengine=$eng $F --rw=randread --bs=$bs --size=$sz --iodepth=16 --verify=crc32c --verify_fatal=1 --verify_only=1 > $o.json 2> $o.err; rc=$?
		probe_off
		s=$(sum $o.bt); src=$?
		say "F $bs $eng: verify exit $rc ($(fio_err $o.json)); $s"
		[ $rc = 0 ] && [ $src = 0 ] || ok=0
	done
	[ $ok = 1 ]
}
kill_readers() {
	local i k p pids s src
	probe_on $G/F-kill.bt
	for k in $(seq 1 40); do
		pids=
		for i in 0 1 2 3; do dd if=$M/v256k.$i.0 of=/dev/null bs=256k iflag=direct 2>/dev/null & pids="$pids $!"; done
		sleep 0.2; kill -9 $pids 2>/dev/null; wait $pids 2>/dev/null
	done
	for k in $(seq 1 40); do
		fio --name=v256k --ioengine=io_uring --directory=$M --direct=1 --numjobs=4 --rw=randread --bs=256k --size=256m --iodepth=64 --time_based --runtime=20 > /dev/null 2>&1 & p=$!
		sleep 0.4; pkill -9 -P $p 2>/dev/null; kill -9 $p 2>/dev/null; wait $p 2>/dev/null
	done
	sleep 2
	probe_off
	s=$(sum $G/F-kill.bt); src=$?
	say "F readers killed 80 times: $s"
	return $src
}
# 0. Before
[ "$(cat /sys/kernel/kexec_crash_loaded)" = 1 ] || { say "kdump not armed"; exit 1; }
[ "$(ss -Htn state established '( sport = :2049 )' | wc -l)" = 0 ] || { say "nfsd has connections: stop"; exit 1; }
grep -q -E ' nfs4? ' /proc/mounts && { say "tardis2 has an NFS mount: stop"; exit 1; }
AUDIT_CLIENT=0 ./settled.sh audit rest > $G/audit.0 2>&1; a=$(tail -1 $G/audit.0); say "before: $a; nfsd $(cat /sys/module/nfsd/srcversion), serves $(cat /proc/fs/nfsd/versions)"
[[ "$a" == *"the settled setting"* ]] || exit 1
[ -e $NFSD_KO ] && [ -e $L/nfs-265-F/fs/nfs/flexfilelayout/nfs_layout_flexfiles.ko ] && [ -e $L/nfs-259-W/fs/nfs/flexfilelayout/nfs_layout_flexfiles.ko ] || { say "a build is missing"; exit 1; }
mountpoint -q /hs/nvme0 || { say "/hs/nvme0 is not mounted"; exit 1; }
dmesg > $G/dmesg.0
# The server: the flexfiles nfsd, NFSv4 on
echo 'install blocklayoutdriver /bin/false' > $NOBLK
[ "$(cat /sys/module/sunrpc/srcversion)" = "$(modinfo -F srcversion $FEAD)" ] || { say "the running sunrpc is not FEAD"; exit 1; }
mv $C $C.round265
SUNRPC_KO=$FEAD NFSD_KO=$NFSD_KO ./swap-sunrpc.sh > $G/swap-in.txt 2>&1
say "swap in: $(tail -2 $G/swap-in.txt | paste -sd ' ')"
systemctl is-active -q nfs-server || { say "nfs-server is not running"; server_back; exit 1; }
EXP_NFSD_V4=on AUDIT_CLIENT=0 ./settled.sh apply > $G/apply-v4.txt 2>&1
say "server: nfsd $(cat /sys/module/nfsd/srcversion), serves $(cat /proc/fs/nfsd/versions), $(cat /proc/fs/nfsd/threads) threads; $(tail -1 $G/apply-v4.txt)"
[ "$(cat /sys/module/nfsd/srcversion)" = "$(modinfo -F srcversion $NFSD_KO)" ] && grep -q -w -e '+4.2' /proc/fs/nfsd/versions && grep -q 'the settled setting' <(tail -1 $G/apply-v4.txt) || { say "not the server wanted"; server_back; exit 1; }
mkdir -p $E && chmod 777 $E && { exportfs -o rw,sync,no_root_squash,insecure,no_subtree_check,pnfs,fsid=9265 127.0.0.1:$E; exportfs -v | grep -q "^$E\b"; } || { say "the export failed"; cleanup; exit 1; }
say "exported with pnfs; waiting 95 s for the grace period"
sleep 95
ok=1
# 1. F
arm F || { cleanup; exit 1; }
timeout 60 bpftrace -q $G/p.bt -c /bin/true > $G/p-check.txt 2>&1 || { say "the probes do not attach: $(grep -i -m2 error $G/p-check.txt)"; cleanup; exit 1; }
wr 256k 256m || { cleanup; exit 1; }
pn=$(awk -v m=" $M " 'index($0, m) {f=1} f && /pnfs=/ {print; exit}' /proc/self/mountstats | grep -o 'pnfs=[^,]*')
say "mountstats: ${pn:-no pnfs= option}"
[[ "$pn" == *FLEX* ]] || { say "the flexfiles layout is not in use: nothing more"; cleanup; exit 1; }
rd 256k 256m || ok=0
wr 4k 32m && rd 4k 32m || ok=0
rm -f $M/v4k.*
say "new kernel warnings: $(warns)"; [ "$(warns)" = 0 ] || ok=0
[ $ok = 1 ] || { say "step 1 failed: nothing more"; rm -f $M/v256k.*; cleanup; exit 1; }
# 2. killed readers
kill_readers || ok=0
say "new kernel warnings: $(warns)"; [ "$(warns)" = 0 ] || ok=0
[ $ok = 1 ] || { say "step 2 failed: nothing more"; rm -f $M/v256k.*; cleanup; exit 1; }
# 3. the trips, then the rate: 4 KiB random READs of the 256 KiB step's files
cat > $G/r.fio <<EOF
[global]
rw=randread
bs=4k
size=256m
time_based
runtime=20
ramp_time=5
direct=1
ioengine=io_uring
fixedbufs=1
iodepth=64
numjobs=4
group_reporting
cpus_allowed=0-7,56-63
directory=$M
filename_format=v256k.\$jobnum.0
[r]
EOF
for a in P F; do
	arm $a || { cleanup; exit 1; }
	fio --output-format=json $G/r.fio > $G/c$a.json 2>&1 & p=$!
	sleep 8
	bpftrace -q $T264/trips264.bt > $G/c$a.bt 2>&1
	wait $p
	read t s r < <(awk '/^@rpc_run_task:/ {t=$2} /^@rpc_async_schedule:/ {s=$2} /^@rpc_async_release:/ {r=$2} END {print t+0, s+0, r+0}' $G/c$a.bt)
	say "count $a ($SRC): $(iops $G/c$a.json) M IOPS probed; a READ: rpciod rpc_async_schedule $(awk -v a=$s -v t=$t 'BEGIN {printf "%.2f", t ? a / t : 0}'), nfsiod rpc_async_release $(awk -v a=$r -v t=$t 'BEGIN {printf "%.2f", t ? a / t : 0}') ($t tasks)"
done
n=0
for a in P F F P; do
	n=$((n + 1)); arm $a || break
	sleep 5
	fio --output-format=json $G/r.fio > $G/$n-$a.json 2>&1 & p=$!
	sleep 8
	perf stat -a -x, -e cycles -o $G/$n-$a.stat -- sleep 10 > /dev/null 2>&1 &
	mpstat 10 1 > $G/$n-$a.mpstat 2>&1
	wait
	cyc=$(awk -F, '$3 == "cycles" {print $1}' $G/$n-$a.stat); m=$(iops $G/$n-$a.json)
	say "run $n $a ($SRC): $m M IOPS, $(awk -v c=${cyc:-0} -v m=${m:-1} 'BEGIN {printf "%.2f k cycles a READ (whole host)", c / 10 / (m * 1e6) / 1e3}'), busy $(awk '$1 == "Average:" && $2 == "all" {printf "%.1f%%", 100 - $NF}' $G/$n-$a.mpstat)"
done
say "new kernel warnings: $(warns)"; [ "$(warns)" = 0 ] || ok=0
rm -f $M/v256k.*
cleanup
[ $ok = 1 ] && say "ff265 PASS" || say "ff265 FAILED"
