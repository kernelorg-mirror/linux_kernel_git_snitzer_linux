#!/bin/bash
# check264.sh: FLAMEGRAPH round 264, step 3, on tardis2 by loopback: the
# real change, 588beb43ebe51 ("NFS: Complete an O_DIRECT READ without a
# trip to nfsiod"; 36cec58f5e8ea and 44253fd35898c until they were
# folded), checked before any rate is measured.
#   R  /var/tmp/zc-run-logs/nfs-264-R2 (nfs C961, the commit; the runs
#      before 18:30 were on nfs-264-R, nfs 2920, 36cec58f5e8ea alone,
#      which also kept a pNFS server's MDS READs on nfsiod)
#   T  /var/tmp/zc-run-logs/nfs-264-T (nfs DDBA, step 2's test build) with
#      direct_trip_test=2: every direct header released in place and the
#      open context put there too, the negative control of step 3
# Each arm: its own export /hs/nvme0/zc264 at 127.0.0.1, NFSv3 (and 4.2
# where said), rsize and wsize 256 KiB, both batching switches on.
# 1. R, LOCALIO off (every direct READ an RPC): for 4 KiB, 256 KiB and
#    1 MiB, files written with crc32c (libaio: the WRITE path, which the
#    commit leaves on nfsiod) and read back verified on io_uring with
#    registered buffers, io_uring, libaio and psync.  Probed all along:
#    where nfs_direct_read_completion() runs (its stack: an RPC worker's
#    leg, the submitter's put, nfsiod, LOCALIO), whether the new release
#    ever sleeps (a switch out of it not runnable), and where the last
#    put of an open context runs (nfs_sb_deactive's stack).
# 2. R, LOCALIO on (Mike: "verify completion with LOCALIO usage"), with
#    localio_direct_request_batching N (the default) and Y: the same
#    reads, the headers counted by route (nfs_local_doio against
#    rpc_run_task), so that a pass is not a pass of nothing.
# 3. R, NFSv4.2, LOCALIO off: 256 KiB on the four engines.
#    Only when nfsd serves 4.2: tardis2's serves NFSv3 alone, so it is
#    reported as not run, and does not fail the rest.
# 4. Lifetime: readers killed with RPCs in flight (dd O_DIRECT and fio on
#    io_uring at iodepth 64, SIGKILL after 0.2 s, 40 times each), then
#    the umount timed.  On R no last put of an open context may run under
#    an RPC worker's leg; on T (the control) it is expected to, which
#    shows the probe sees it.  R on NFSv3 with LOCALIO off and on, and on
#    4.2; T on NFSv3.
# Nothing after a step that fails.  The audit leaves 106 out.
set -u
X=/home/serviceadmin/snitm/kernel/linux/NFSD_TCP_WRITE_ZEROCOPY/xeu-rig; cd "$X" || exit 1
. ./common.sh > /dev/null 2>&1
R=$X/../FLAMEGRAPH/264-client-trips G=$L/check264; mkdir -p $G
say() { echo "$(date +%T) $*"; }
E=/hs/nvme0/zc264 M=/mnt/zc264
umnt() { mountpoint -q $M || return 0; local t0=$(date +%s.%N); timeout 120 umount $M; local rc=$?; say "umount: exit $rc in $(awk -v a=$t0 -v b=$(date +%s.%N) 'BEGIN {printf "%.1f", b - a}') s"; return $rc; }
unload() { for m in nfsv4 nfsidmap nfsv3 nfs; do lsmod | grep -q "^$m " && rmmod $m; done; true; }
arm() {	# arm R|T <localio Y|N> <vers> [nfs parameters]
	local d=$L/nfs-264-$1 lio=$2 v=$3; shift 3
	[ ${d##*-} = R ] && d=${d}2
	umnt || return 1; unload
	modprobe -a nfs_dio nfs_acl || return 1
	insmod $d/fs/nfs/nfs.ko localio_enabled=$lio direct_read_batching=1 direct_write_batching=1 "$@" || return 1
	insmod $d/fs/nfs/nfsv3.ko || return 1
	if [ $v != 3 ]; then modprobe -a dns_resolver 2>/dev/null; insmod $d/fs/nfs/nfsidmap.ko && insmod $d/fs/nfs/nfsv4.ko || { say "nfsv4.ko did not load"; return 1; }; fi
	local o=vers=3,nolock; [ $v != 3 ] && o=vers=$v
	mkdir -p $M && mount -t nfs -o $o,proto=tcp,sec=sys,rsize=262144,wsize=262144 127.0.0.1:$E $M || { say "mount failed"; return 1; }
	say "arm: nfs $(cat /sys/module/nfs/srcversion), NFSv$v, localio_enabled $(cat /sys/module/nfs/parameters/localio_enabled), localio_direct_request_batching $(cat /sys/module/nfs/parameters/localio_direct_request_batching), direct_trip_test $(cat /sys/module/nfs/parameters/direct_trip_test 2>/dev/null || echo -)"
}
cleanup() {
	umnt; unload
	lsmod | grep -q '^nfs_dio ' && rmmod nfs_dio 2>/dev/null
	exportfs -u 127.0.0.1:$E 2>/dev/null; rm -rf $E; rmdir $M 2>/dev/null
	say "after: NFS client modules loaded: $(lsmod | grep -c -E '^(nfs|nfsv3|nfsv4) '); $(AUDIT_CLIENT=0 ./settled.sh audit rest 2>&1 | tail -1)"
}
warns() { dmesg | diff $G/dmesg.0 - | grep -c -i -E 'WARNING|BUG|Oops|Call Trace|hung|timed out|blocked for'; }
[ "$(cat /sys/kernel/kexec_crash_loaded)" = 1 ] || { say "kdump not armed"; exit 1; }
grep -q -E ' nfs4? ' /proc/mounts && { say "tardis2 has an NFS mount: stop"; exit 1; }
[ "$(ss -Htn state established '( sport = :2049 )' | wc -l)" = 0 ] || { say "nfsd has connections: stop"; exit 1; }
[ "${ONLY:-}" = v42 ] && export EXP_NFSD_V4=on
AUDIT_CLIENT=0 ./settled.sh audit rest > $G/audit.0 2>&1; a=$(tail -1 $G/audit.0); say "before: $a"
[[ "$a" == *"the settled setting"* ]] || { grep BAD $G/audit.0; exit 1; }
mountpoint -q /hs/nvme0 || { say "/hs/nvme0 is not mounted"; exit 1; }
dmesg > $G/dmesg.0
# With nfsd serving NFSv4 (ONLY=v42), nfs-utils 3.1.1's exportfs exits 1
# though the export is made: what decides is exportfs -v listing it.
mkdir -p $E && chmod 777 $E && { exportfs -o rw,sync,no_root_squash,insecure,no_subtree_check,fsid=9264 127.0.0.1:$E; exportfs -v | grep -q "^$E\b"; } || { say "the export of $E failed"; exit 1; }
F="--directory=$M --direct=1 --group_reporting --output-format=json --numjobs=4"
# The probes.  $1: 1 when the build has nfs_pgio_direct_read_release.
# fentry and fexit for it: the first run's kprobe counted each call twice and
# its kretprobe left the mark set, so every later sleep of the worker counted.
bt() {
	cat <<'EOF'
kprobe:nfs_direct_read_completion { @where[kstack(18)] = count(); @reads = count(); }
kprobe:nfs_sb_deactive { @deact[comm, kstack(18)] = count(); }
kprobe:nfs_free_open_context_work { @ctx_on_nfsiod = count(); }
kprobe:rpc_async_release { @nfsiod_release = count(); }
kprobe:rpc_run_task { @rpc_tasks = count(); }
kprobe:nfs_local_doio { @local_headers = count(); }
EOF
	[ "$1" = 1 ] && cat <<'EOF'
fentry:nfs:nfs_pgio_direct_read_release { @in[tid] = 1; @in_place = count(); }
fexit:nfs:nfs_pgio_direct_read_release { delete(@in[tid]); }
tracepoint:sched:sched_switch /@in[tid] && args.prev_state != 0/ { @slept[kstack(12)] = count(); }
EOF
}
# sum <bt output>: the completions by where they ran, and the rest.
sum() { python3 - $1 <<'EOF'
import re, sys
t = open(sys.argv[1]).read()
def scalar(n):
    m = re.search(r'^@%s: (\d+)' % n, t, re.M); return int(m.group(1)) if m else 0
def maps(n):
    return [(k, int(c)) for k, c in re.findall(r'^@%s\[(.*?)\]: (\d+)' % n, t, re.M | re.S)]
w = {}
for k, c in maps('where'):
    if 'nfs_local' in k: cl = 'LOCALIO'
    elif re.search(r'irq|softirq', k): cl = 'IRQ'
    elif 'rpc_async_release' in k: cl = 'nfsiod'
    elif 'rpc_async_schedule' in k: cl = 'RPC worker'
    elif 'rpc_put_task_async' in k or 'nfs_initiate_pgio' in k: cl = 'submitter'
    else: cl = 'OTHER'
    w[cl] = w.get(cl, 0) + c
d = {}
for k, c in maps('deact'):
    if 'rpc_async_schedule' in k or '__rpc_execute' in k: cl = 'UNDER AN RPC WORKER'
    elif 'nfs_free_open_context_work' in k: cl = 'nfsiod'
    else: cl = 'a task'
    d[cl] = d.get(cl, 0) + c
# A preempted task is switched out with a state that is not 0 too
# (TASK_REPORT_MAX): the second run counted one, preempted from an
# interrupt in mod_node_page_state().  Preempted is not asleep.
slept = sum(c for k, c in maps('slept') if 'preempt_schedule' not in k)
preempted = sum(c for k, c in maps('slept') if 'preempt_schedule' in k)
print("READ completions %d: %s; headers by RPC %d, local %d; released in place %d, on nfsiod %d; slept in the release %d (preempted %d); last context puts: %s (%d by nfsiod's work)" % (
    scalar('reads'), ', '.join('%s %d' % x for x in sorted(w.items())) or '-', scalar('rpc_tasks'), scalar('local_headers'),
    scalar('in_place'), scalar('nfsiod_release'), slept, preempted, ', '.join('%s %d' % x for x in sorted(d.items())) or 'none', scalar('ctx_on_nfsiod')))
bad = w.get('IRQ', 0) + w.get('OTHER', 0) + slept + d.get('UNDER AN RPC WORKER', 0)
if not scalar('reads'): print("NO COMPLETION SEEN: the probes did not attach or nothing was read"); bad = 1
sys.exit(1 if bad else 0)
EOF
}
probe_on() { bt $1 > $G/p.bt; timeout 900 bpftrace -q $G/p.bt > $2 2>&1 & BTP=$!; sleep 4; }
probe_off() { kill -INT $BTP 2>/dev/null; wait $BTP 2>/dev/null; }
fio_err() { python3 -c 'import json,sys; t=open(sys.argv[1]).read(); t=t[t.index("{"):]; j=json.loads(t)["jobs"][0]; print("error %d, %.2f GiB" % (j["error"], (j["read"]["io_bytes"] + j["write"]["io_bytes"]) / 2**30))' $1 2>&1 | tail -1; }
wr() {	# wr <bs> <size a job>
	fio --name=v$1 --ioengine=libaio $F --rw=write --bs=$1 --size=$2 --iodepth=16 --verify=crc32c --do_verify=0 > $G/w$1.json 2> $G/w$1.err || { say "write $1 failed: $(tail -1 $G/w$1.err)"; return 1; }
	sync
}
rd() {	# rd <tag> <new release 0|1> <bs> <size a job>: read back verified on each engine, probed
	local tag=$1 nr=$2 bs=$3 sz=$4 eng rc ok=1 o
	for eng in "io_uring --fixedbufs=1" io_uring libaio psync; do
		o=$G/$tag-$bs-$(tr -d ' =-' <<< "$eng")
		echo 3 > /proc/sys/vm/drop_caches
		probe_on $nr $o.bt
		fio --name=v$bs --ioengine=$eng $F --rw=randread --bs=$bs --size=$sz --iodepth=16 --verify=crc32c --verify_fatal=1 --verify_only=1 > $o.json 2> $o.err; rc=$?
		probe_off
		s=$(sum $o.bt); src=$?
		say "$tag $bs $eng: verify exit $rc ($(fio_err $o.json)); $s"
		[ $rc = 0 ] && [ $src = 0 ] || ok=0
	done
	[ $ok = 1 ]
}
kill_readers() {	# kill_readers <tag> <new release 0|1>: needs fio's v1m.0.0 to v1m.3.0
	local tag=$1 nr=$2 i k p pids
	probe_on $nr $G/$tag-kill.bt
	for k in $(seq 1 40); do
		pids=
		for i in 0 1 2 3; do dd if=$M/v1m.$i.0 of=/dev/null bs=1M iflag=direct 2>/dev/null & pids="$pids $!"; done
		sleep 0.2; kill -9 $pids 2>/dev/null; wait $pids 2>/dev/null
	done
	for k in $(seq 1 40); do
		fio --name=v1m --ioengine=io_uring --directory=$M --direct=1 --numjobs=4 --rw=randread --bs=256k --size=512m --iodepth=64 --time_based --runtime=20 > /dev/null 2>&1 & p=$!
		sleep 0.4; pkill -9 -P $p 2>/dev/null; kill -9 $p 2>/dev/null; wait $p 2>/dev/null
	done
	sleep 2
	probe_off
	s=$(sum $G/$tag-kill.bt); src=$?
	say "$tag readers killed 80 times: $s"
	return $src
}
ok=1
# ONLY=v42 (v42-264.sh, with nfsd serving 4.2 for it): step 3 alone, with
# its own 1 MiB files for the killed readers.
if [ "${ONLY:-}" != v42 ]; then
# 1. R, LOCALIO off
arm R N 3 || { cleanup; exit 1; }
for b in 4k:32m 256k:256m 1m:512m; do
	wr ${b%:*} ${b#*:} && rd R-rpc 1 ${b%:*} ${b#*:} || ok=0
	[ ${b%:*} = 1m ] || rm -f $M/v${b%:*}.*
done
say "new kernel warnings: $(warns)"; [ "$(warns)" = 0 ] || ok=0
[ $ok = 1 ] || { say "step 1 failed: nothing more"; cleanup; exit 1; }
# 4a. the lifetime case on R, NFSv3, LOCALIO off (the 1 MiB files are there)
kill_readers R-rpc 1 || ok=0
say "new kernel warnings: $(warns)"; [ "$(warns)" = 0 ] || ok=0
[ $ok = 1 ] || { say "step 4a failed: nothing more"; cleanup; exit 1; }
# 2. R, LOCALIO on
for lb in N Y; do
	arm R Y 3 localio_direct_request_batching=$lb || { cleanup; exit 1; }
	for b in 4k:32m 256k:256m 1m:512m; do
		[ ${b%:*} = 1m ] || wr ${b%:*} ${b#*:} || ok=0
		rd R-localio-$lb 1 ${b%:*} ${b#*:} || ok=0
		[ ${b%:*} = 1m ] || rm -f $M/v${b%:*}.*
	done
	kill_readers R-localio-$lb 1 || ok=0
	say "new kernel warnings: $(warns)"; [ "$(warns)" = 0 ] || ok=0
done
[ $ok = 1 ] || { say "step 2 failed: nothing more"; cleanup; exit 1; }
fi
# 3. R, NFSv4.2, LOCALIO off
if ! grep -q -w -e '+4.2' /proc/fs/nfsd/versions; then
	say "NFSv4.2 NOT RUN: nfsd serves $(cat /proc/fs/nfsd/versions); serving 4.2 means restarting nfsd off the settled setting, which is Mike's to say"
elif arm R N 4.2; then
	wr 256k 256m && rd R-v42 1 256k 256m || ok=0
	rm -f $M/v256k.*
	if [ "${ONLY:-}" = v42 ]; then wr 1m 512m && rd R-v42 1 1m 512m || ok=0; fi
	kill_readers R-v42 1 || ok=0
	say "new kernel warnings: $(warns)"; [ "$(warns)" = 0 ] || ok=0
else
	say "NFSv4.2 not run"; ok=0
fi
[ $ok = 1 ] || { say "step 3 failed: no control"; cleanup; exit 1; }
if [ "${ONLY:-}" = v42 ]; then rm -f $M/v1m.*; cleanup; [ $ok = 1 ] && say "check264 v42 PASS" || say "check264 v42 FAILED"; exit $((1 - ok)); fi
# 4b. the control: T, every direct header released in place with its context
arm T N 3 direct_trip_test=2 || { cleanup; exit 1; }
kill_readers T-control 0; say "the control's probe: exit $? (1 expected: a last put under an RPC worker)"
say "new kernel warnings: $(warns)"
rm -f $M/v1m.*
cleanup
[ $ok = 1 ] && say "check264 PASS" || say "check264 FAILED"
