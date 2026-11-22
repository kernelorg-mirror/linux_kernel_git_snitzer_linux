#!/bin/bash
# passes-rbcount.sh: FLAMEGRAPH round 177, the WRITE and READ passes
# with svc_rtc_rebalance_count Y, before it goes into settled.sh (Mike,
# 22 November: "if the passes are clean, add rebalance_count Y to
# settled.sh after verifying that rebalance_count Y allows passes to be
# clean").  The count rule acts only while the rebalancer runs, and at
# rest svc_rtc_rebalance_ms is 0, so the passes run with
# EXP_RTC_REBALANCE_COUNT=Y and EXP_RTC_REBALANCE_MS=250 (settled-iops.sh's
# period), the code live in them: write-check.sh as t2-r1463 and
# read-check.sh as r1464, then settled.sh apply at rest (the passes' own
# apply after keeps their environment), with the connections a CPU and
# the moves from rtc_stats after each.
set -u
X=/home/serviceadmin/snitm/kernel/linux/NFSD_TCP_WRITE_ZEROCOPY/xeu-rig; cd "$X" || exit 1
. ./common.sh > /dev/null 2>&1
RS=/sys/kernel/debug/nfsd/rtc_stats P=/sys/module/sunrpc/parameters
say() { echo "$(date +%T) $*"; }
for n in 1463 1464; do [ -e $L/t2-r$n ] && { say "t2-r$n exists"; exit 1; }; done
[ -e $P/svc_rtc_rebalance_count ] || { say "this sunrpc has no svc_rtc_rebalance_count"; exit 1; }
rest() { ./settled.sh apply > /var/tmp/zc-run-logs/passes-rbcount-rest.txt 2>&1; say "rest: $(tail -1 /var/tmp/zc-run-logs/passes-rbcount-rest.txt); count $(cat $P/svc_rtc_rebalance_count), ms $(cat $P/svc_rtc_rebalance_ms)"; }
trap rest EXIT
export EXP_RTC_REBALANCE_COUNT=Y EXP_RTC_REBALANCE_MS=250
say "start: rebalanced $(awk '$1=="rebalanced"{print $2}' $RS)"
./write-check.sh 1463; say "  count $(cat $P/svc_rtc_rebalance_count), ms $(cat $P/svc_rtc_rebalance_ms), rebalanced $(awk '$1=="rebalanced"{print $2}' $RS)"
./read-check.sh 1464; say "  count $(cat $P/svc_rtc_rebalance_count), ms $(cat $P/svc_rtc_rebalance_ms), rebalanced $(awk '$1=="rebalanced"{print $2}' $RS)"
say "passes-rbcount all done"
