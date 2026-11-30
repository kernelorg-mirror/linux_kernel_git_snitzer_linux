#!/bin/bash
# thread-calls.sh: FLAMEGRAPH round 185, which calls send 6% to threads
# (Mike, 24 November: "look into which calls send 6% to threads").  In
# every IOPS run since round 182 about 6% of enqueues are "undiverted":
# sent to a thread because the connection carries SVC_RTC_THREAD_CALLS.
# Yet fallback_not_fast, the peek that sets it, counts only ~130 a run,
# so the mark is set rarely and stays: svc_rtc_note_call(), which a
# thread's receive runs to clear it on a READ, returns early or does not
# clear.  One IOPS run, t2-r1613 (N=), profile-place.sh at settled-iops; from
# the load's start, 8 s of thread-calls.bt: on a marked
# connection, what each note_call sees (the caller, rq_deferred,
# RQ_RTC_TRY, the head's length, the call header) and whether the mark
# is cleared after; the programs, versions and procedures nfsd threads
# dispatch; and the connections the marked calls are on.  BT=
# undiverted.bt traces the enqueues sent to threads instead.
set -u
X=/home/serviceadmin/snitm/kernel/linux/NFSD_TCP_WRITE_ZEROCOPY/xeu-rig; cd "$X" || exit 1
. ./common.sh > /dev/null 2>&1
D=$(cd ../FLAMEGRAPH/185-recv-budget && pwd)
n=${N:-1613} O=$L/thread-calls-185-$n; mkdir -p $O
say() { echo "$(date +%T) $*"; }
[ -e $L/t2-r$n ] && { say "t2-r$n exists"; exit 1; }
[ "$(cat /sys/module/sunrpc/srcversion)" = EF5C4F276ACB7ADF5A4CCA3 ] || { say "sunrpc is not EF5C"; exit 1; }
XFS_SV=8082C5154EB3A88DD14CE37 SUNRPC_SV=EF5C4F276ACB7ADF5A4CCA3 NFSD_SV=3B322B07C681FF4DDC51542 \
	../FLAMEGRAPH/175-xfs-ilock/profile-place.sh $n 1 > $O/run.out 2>&1 &
pid=$!
# the load starts as the run writes its run/audit.txt (t2-r1611 traced
# before it: "profile at" is printed before the IOPS setting is applied)
until [ -e $L/t2-r$n/run/audit.txt ] || ! kill -0 $pid 2>/dev/null; do sleep 1; done
sleep 2
say "tracing 8 s"
bpftrace -e "$(cat $D/${BT:-thread-calls.bt}) interval:s:8 { exit(); }" > $O/bpftrace.txt 2>&1
say "traced"
wait $pid
grep -E "M IOPS|: server [0-9.]+ us|replies/pass|after:" $O/run.out
say "thread-calls done"
