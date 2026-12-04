#!/bin/bash
# ab-recycle256.sh: FLAMEGRAPH round 181, svc_reply_recycle 256 against
# 128 (Mike, 24 November: "256 was able to get 3.83 M IOPS though, did
# you test 256 for READ?", then "yes, settle 128 then queue the 256
# tests").  The sweep's single runs read 3.83 M at 256 and 3.77 at 128,
# inside the runs' spread; 128 reused 94% of its pages, 256 nearly all.
# Waits for ab-recycle128-read.sh's last line and for settled.sh to hold
# 128, then READ passes t2-r1553 at 256, r1554 at 128, r1555 at 256,
# r1556 at 128 (read-check.sh, each port's qdisc requeues across each),
# then IOPS profile runs t2-r1557 at 128, r1558 at 256, r1559 at 128,
# r1560 at 256 (round 175's profile-place.sh at settled-iops), the
# recycle's counters after each; EXP_REPLY_RECYCLE for 256, the settled
# 128 otherwise.  Then settled.sh apply.  sunrpc 5C3E, nfsd 3B32.
set -u
X=/home/serviceadmin/snitm/kernel/linux/NFSD_TCP_WRITE_ZEROCOPY/xeu-rig; cd "$X" || exit 1
. ./common.sh > /dev/null 2>&1
P=/sys/module/sunrpc/parameters
say() { echo "$(date +%T) $*"; }
until grep -q 'ab-recycle128-read all done' $L/ab-recycle128-read-181.log; do sleep 10; done
until grep -q '^REPLY_RECYCLE=128$' settled.sh; do sleep 10; done
for n in $(seq 1553 1560); do [ -e $L/t2-r$n ] && { say "t2-r$n exists"; exit 1; }; done
[ "$(cat /sys/kernel/kexec_crash_loaded)" = 1 ] || { say "kdump not armed"; exit 1; }
rq() { for d in enp161s0f0 enp164s0f0; do tc -s qdisc show dev $d | awk '/^qdisc mq/ {getline; print $NF}' | tr -d ')'; done | paste -sd' '; }
for r in 1553:256 1554:128 1555:256 1556:128; do
	n=${r%%:*} v=${r##*:}
	say "t2-r$n: READ pass, svc_reply_recycle $v"
	q0=$(rq)
	EXP_REPLY_RECYCLE=$v ./read-check.sh $n
	q1=$(rq)
	say "t2-r$n recycle $(cat $P/svc_reply_recycle) $(grep -E '^drives of|^server CPUs busy|retransmits' $L/t2-r$n/run/summary.txt | tr '\n' ' ')"
	say "t2-r$n qdisc requeues a b: $q0 -> $q1"
done
for r in 1557:128 1558:256 1559:128 1560:256; do
	n=${r%%:*} v=${r##*:}
	say "t2-r$n: IOPS, svc_reply_recycle $v"
	EXP_REPLY_RECYCLE=$v RTC_SNAP=1 SUNRPC_SV=$(cat /sys/module/sunrpc/srcversion) \
		NFSD_SV=$(cat /sys/module/nfsd/srcversion) ../FLAMEGRAPH/175-xfs-ilock/profile-place.sh $n 1
	say "t2-r$n recycle $(cat $P/svc_reply_recycle): $(cat $P/svc_reply_recycle_stats)"
done
./settled.sh apply > /dev/null 2>&1
say "after: svc_reply_recycle $(cat $P/svc_reply_recycle); $(./settled.sh audit rest 2>&1 | tail -1)"
say "ab-recycle256 all done"
