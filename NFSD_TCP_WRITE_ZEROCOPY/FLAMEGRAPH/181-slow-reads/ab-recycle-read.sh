#!/bin/bash
# ab-recycle-read.sh: FLAMEGRAPH round 181, READ passes with the reply
# page recycle off and on (Mike, 24 November: "yes, queue the recycle
# A/B").  The slow READ passes and the busier rings began on this boot,
# which is also the first with round 178's svc_reply_recycle at 1024;
# no READ pass on this boot ran with it off.  Waits for readprof.sh's
# last line, then t2-r1536 at 0, r1537 at 1024, r1538 at 0, r1539 at
# 1024 (EXP_REPLY_RECYCLE, no module swap), each read-check.sh at the
# settled setting otherwise, with each port's qdisc requeues across the
# pass; then settled.sh apply puts 1024 back.  sunrpc 5C3E, nfsd 3B32.
set -u
X=/home/serviceadmin/snitm/kernel/linux/NFSD_TCP_WRITE_ZEROCOPY/xeu-rig; cd "$X" || exit 1
. ./common.sh > /dev/null 2>&1
say() { echo "$(date +%T) $*"; }
until grep -q 'readprof all done' $L/readprof-181.log; do sleep 10; done
rq() { for d in enp161s0f0 enp164s0f0; do tc -s qdisc show dev $d | awk '/^qdisc mq/ {getline; print $NF}' | tr -d ')'; done | paste -sd' '; }
for r in 1536:0 1537:1024 1538:0 1539:1024; do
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
say "ab-recycle-read all done"
