#!/bin/bash
# passes268e.sh <run>: FLAMEGRAPH round 268, seventh part (Mike, 12
# December: "yes, run both passes").
# 1. t2-r<run>: a framed READ pass (frame.sh) at Y, the settled setting,
#    with sunrpc.svc_s0_stats=1 for its length (the S-0 drain counters,
#    in rtc_stats, read before and after), segs.sh (segments a 256 KiB
#    NVMe command), rtcsnap.sh, and the recycle stats before and after.
#    svc_s0_stats back to 0 after.
# 2. t2-r<run+1>: prof-read.sh at svc_reply_tx_volatile N, the setting
#    of round 260's t2-r2189 (84.32), so its profile compares like for
#    like; segs.sh beside it.  The switch is set before the run's mount,
#    held by EXP_REPLY_TX_VOLATILE through the run's settled.sh apply,
#    and Y again after and on any exit.
# Logs in $L (/dev/shm/zc-run-logs), copied to the client's
# /var/tmp/tardis2-runlogs.
set -u
X=/home/serviceadmin/snitm/kernel/linux/NFSD_TCP_WRITE_ZEROCOPY/xeu-rig; cd "$X" || exit 1
export L=${L:-/dev/shm/zc-run-logs}
. ./common.sh > /dev/null 2>&1
R=../FLAMEGRAPH/268-passes-573
P=/sys/module/sunrpc/parameters
G=$L/passes-268; mkdir -p $G
say() { echo "$(date +%T) $*"; }
keep() { tar -C $L -cf - "$@" | $SSHC "mkdir -p /var/tmp/tardis2-runlogs && tar -C /var/tmp/tardis2-runlogs -xf -"; }
n=${1:?run}; m=$((n + 1))
for i in $n $m; do [ -e $L/t2-r$i ] && { say "t2-r$i exists"; exit 1; }; done
[ "$(cat $P/svc_reply_tx_volatile)" = Y ] || { say "svc_reply_tx_volatile is not Y"; exit 1; }
[ "$(cat $P/svc_s0_stats)" = 0 ] || { say "svc_s0_stats is not 0"; exit 1; }
./settled.sh audit rest 2>&1 | tail -1 | grep -q 'the settled setting' || { say "not settled"; exit 1; }
trap 'echo 0 > $P/svc_s0_stats; echo Y > $P/svc_reply_tx_volatile; unset EXP_REPLY_TX_VOLATILE; ./settled.sh apply > /dev/null 2>&1; say "on exit: svc_s0_stats $(cat $P/svc_s0_stats), svc_reply_tx_volatile $(cat $P/svc_reply_tx_volatile), $(./settled.sh audit rest 2>&1 | tail -1)"' EXIT

# 1. framed READ at Y with the S-0 counters on
mkdir -p $G/s0-$n
cat /sys/kernel/debug/nfsd/rtc_stats > $G/s0-$n/rtc_stats.before
cat $P/svc_reply_recycle_stats > $G/s0-$n/recycle.before; cat $P/svc_reply_tx_volatile_stats > $G/s0-$n/volatile.before
echo 1 > $P/svc_s0_stats
$R/segs.sh $G/segs-$n $L/t2-r$n/run/wire-sec.tsv > $G/segs-$n.log 2>&1 &
L=$L $R/rtcsnap.sh $n > $G/rtcsnap-$n.log 2>&1 &
../FLAMEGRAPH/186-read-pass-profile/frame.sh $n > $G/frame-$n.log 2>&1
sleep 15; kill $(jobs -p) 2> /dev/null	# a sampler still waiting: the pass never reached full rate
wait
echo 0 > $P/svc_s0_stats
cat /sys/kernel/debug/nfsd/rtc_stats > $G/s0-$n/rtc_stats.after
cat $P/svc_reply_recycle_stats > $G/s0-$n/recycle.after; cat $P/svc_reply_tx_volatile_stats > $G/s0-$n/volatile.after
say "t2-r$n Y, S-0 counters on: $(grep 'check:' $G/frame-$n.log | sed 's/.*check: //')"
say "t2-r$n: $(grep ' DMA ' $G/frame-$n.log | sed 's/^t2-r[0-9]*: //')"
say "t2-r$n S-0 drain counters, after minus before:"
paste <(grep -E '^(drain|s0)_' $G/s0-$n/rtc_stats.before) <(grep -E '^(drain|s0)_' $G/s0-$n/rtc_stats.after) | awk '{printf "    %s %d\n", $1, $4 - $2}'
say "t2-r$n segments a 256 KiB command: $(tail -1 $G/segs-$n/segs-summary.txt)"
say "t2-r$n recycle: before $(cat $G/s0-$n/recycle.before) | after $(cat $G/s0-$n/recycle.after)"
say "t2-r$n volatile: before $(cat $G/s0-$n/volatile.before) | after $(cat $G/s0-$n/volatile.after)"
keep t2-r$n passes-268 || say "copy of t2-r$n to the client failed"
sleep 30

# 2. profiled READ at N
./step.sh $G vol-$m-N sh -c "echo N > $P/svc_reply_tx_volatile" || exit 1
export EXP_REPLY_TX_VOLATILE=N
[ "$(cat $P/svc_reply_tx_volatile)" = N ] || { say "svc_reply_tx_volatile not N"; exit 1; }
$R/segs.sh $G/segs-$m $L/t2-r$m/run/wire-sec.tsv > $G/segs-$m.log 2>&1 &
./prof-read.sh $m "round 268: build 573's READ at N" > $G/prof-$m.log 2>&1
sleep 15; kill $(jobs -p) 2> /dev/null
wait
echo Y > $P/svc_reply_tx_volatile; unset EXP_REPLY_TX_VOLATILE
say "t2-r$m N, profiled: $(grep -E 'PASS|RERUN|FAIL' $G/prof-$m.log | head -1 | sed 's/^[0-9:]* //')"
grep -E '^[0-9:]+ (server|client|k cycles)' $G/prof-$m.log | sed 's/^[0-9:]* /    /'
say "t2-r$m segments a 256 KiB command: $(tail -1 $G/segs-$m/segs-summary.txt)"
keep t2-r$m passes-268 || say "copy of t2-r$m to the client failed"
say "passes268e all done"
