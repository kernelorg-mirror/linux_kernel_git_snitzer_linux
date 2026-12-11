#!/bin/bash
# ab-recycle128-read.sh: FLAMEGRAPH round 181, READ passes with the reply
# page recycle at 128 and off (Mike, 24 November: "Then see if that
# same setting allows for READ passes to be over 82.  If not, then it
# would seem that recycle may need to become an IOPS-only setting in
# settled-iops.sh").  The IOPS sweep (t2-r1540 to r1548) keeps the
# gain from 64 on: 3.77 M at 64 and 128 against 3.68 and 3.69 at 0, the
# recycle reusing 80% of its pages at 64 and 94% at 128; READ passes
# at 1024 held about 164 pages an nfsd CPU, so 256 would barely bind
# them.  Waits for sweep-recycle-iops.sh's last line, then t2-r1549 at
# 128, r1550 at 0, r1551 at 128, r1552 at 0 (EXP_REPLY_RECYCLE), each
# read-check.sh with each port's qdisc requeues across the pass; then
# settled.sh apply.  sunrpc 5C3E, nfsd 3B32.
set -u
X=/home/serviceadmin/snitm/kernel/linux/NFSD_TCP_WRITE_ZEROCOPY/xeu-rig; cd "$X" || exit 1
. ./common.sh > /dev/null 2>&1
say() { echo "$(date +%T) $*"; }
until grep -q 'sweep-recycle-iops all done' $L/sweep-recycle-iops-181.log; do sleep 10; done
rq() { for d in enp161s0f0 enp164s0f0; do tc -s qdisc show dev $d | awk '/^qdisc mq/ {getline; print $NF}' | tr -d ')'; done | paste -sd' '; }
for r in 1549:128 1550:0 1551:128 1552:0; do
	n=${r%%:*} v=${r##*:}
	[ -e $L/t2-r$n ] && { say "t2-r$n exists"; exit 1; }
	say "t2-r$n: READ pass, svc_reply_recycle $v"
	q0=$(rq)
	EXP_REPLY_RECYCLE=$v ./read-check.sh $n
	q1=$(rq)
	say "t2-r$n recycle $(cat /sys/module/sunrpc/parameters/svc_reply_recycle) $(grep -E '^drives of|^server CPUs busy|retransmits' $L/t2-r$n/run/summary.txt | tr '\n' ' ')"
	say "t2-r$n qdisc requeues a b: $q0 -> $q1"
done
./settled.sh apply > /dev/null 2>&1
say "after: svc_reply_recycle $(cat /sys/module/sunrpc/parameters/svc_reply_recycle); $(./settled.sh audit rest 2>&1 | tail -1)"
say "ab-recycle128-read all done"
