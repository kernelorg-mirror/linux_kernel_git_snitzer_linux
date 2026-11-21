#!/bin/bash
# trace-inodegc.sh <n>: FLAMEGRAPH round 175, who hands a deleted file's
# inode to XFS's inodegc, and on which CPU (Mike, 21 November: "do the
# trace after the runs finish").  One IOPS run (round 174's iops.sh, at
# settled-iops.sh) with twoport.sh's BAL_RM=1, which deletes the
# placement's bal-* files after its load as twoport.sh did until today,
# and through it bpftrace on the server: each xfs_inodegc_queue() by CPU,
# task and kernel stack; each xfs_inodegc_worker and xfs_inactive() by
# CPU; the first and last queue time against the run's start.  Into
# $L/t2-r<n>/inodegc.txt.
cd /home/serviceadmin/snitm/kernel/linux/NFSD_TCP_WRITE_ZEROCOPY/xeu-rig || exit 1
. ./common.sh > /dev/null 2>&1
n=${1:?trace-inodegc.sh <n>}
say() { echo "$(date +%T) $*"; }
[ -e $L/t2-r$n ] && { say "t2-r$n exists"; exit 1; }
mkdir -p /var/tmp/zc-run-logs/546
T=/var/tmp/zc-run-logs/546/t2-r$n.inodegc.txt
bpftrace -e '
BEGIN { @t0 = nsecs; }
kprobe:xfs_inodegc_queue {
	@queue[cpu, comm, kstack(16)] = count();
	@queue_cpu[cpu] = count();
	if (@first == 0) { @first = (nsecs - @t0) / 1000000; }
	@last = (nsecs - @t0) / 1000000;
}
tracepoint:xfs:xfs_inodegc_worker { @worker_cpu[cpu] = count(); }
kprobe:xfs_inactive { @inactive_cpu[cpu] = count(); }
END { clear(@t0); }' > $T 2>&1 &
bp=$!
sleep 5
kill -0 $bp 2>/dev/null || { say "bpftrace did not start: $(tail -3 $T)"; exit 1; }
say "bpftrace $bp on; t2-r$n with BAL_RM=1"
export BAL_RM=1
../FLAMEGRAPH/174-kernel-ee747d2/iops.sh $n
unset BAL_RM
sleep 20	# the inactivation outlasts the run
kill -INT $bp; wait $bp
mkdir -p $L/t2-r$n; cp $T $L/t2-r$n/inodegc.txt
say "first and last queue, ms after bpftrace began: $(grep -E '^@(first|last)' $T | tr '\n' ' ')"
say "trace-inodegc done"
