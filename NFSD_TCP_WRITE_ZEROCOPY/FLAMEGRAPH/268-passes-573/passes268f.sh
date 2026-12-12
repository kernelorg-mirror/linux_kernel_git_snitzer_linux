#!/bin/bash
# passes268f.sh <run>: FLAMEGRAPH round 268, t2-r2279 again at
# svc_reply_tx_volatile N, the setting build 558 ran at (t2-r2189,
# 84.32), so that it compares with 558: Mike, 12 December, after
# t2-r2279 ran at Y: "you were supposed to have that at N".  A framed
# READ pass (frame.sh) with sunrpc.svc_s0_stats=1 for its length,
# segs.sh (now on blk_mq_start_request), rtcsnap.sh, and the recycle
# stats before and after.  Waits for passes268e.sh to end first.  The
# switch is set before the run's mount, held by EXP_REPLY_TX_VOLATILE
# through the run's settled.sh apply, and back to the settled value
# after and on any exit; svc_s0_stats back to 0.
set -u
X=/home/serviceadmin/snitm/kernel/linux/NFSD_TCP_WRITE_ZEROCOPY/xeu-rig; cd "$X" || exit 1
export L=${L:-/dev/shm/zc-run-logs}
. ./common.sh > /dev/null 2>&1
R=../FLAMEGRAPH/268-passes-573
P=/sys/module/sunrpc/parameters
G=$L/passes-268; mkdir -p $G
say() { echo "$(date +%T) $*"; }
keep() { tar -C $L -cf - "$@" | $SSHC "mkdir -p /var/tmp/tardis2-runlogs && tar -C /var/tmp/tardis2-runlogs -xf -"; }
n=${1:?run}
while pgrep -f '[p]asses268e\.sh' > /dev/null; do sleep 5; done
[ -e $L/t2-r$n ] && { say "t2-r$n exists"; exit 1; }
[ "$(cat $P/svc_s0_stats)" = 0 ] || { say "svc_s0_stats is not 0"; exit 1; }
[ "$(ss -Htn state established '( sport = :2049 )' | wc -l)" = 0 ] || { say "a client is connected"; exit 1; }
trap 'echo 0 > $P/svc_s0_stats; unset EXP_REPLY_TX_VOLATILE; ./settled.sh apply > /dev/null 2>&1; say "on exit: svc_s0_stats $(cat $P/svc_s0_stats), svc_reply_tx_volatile $(cat $P/svc_reply_tx_volatile), $(./settled.sh audit rest 2>&1 | tail -1)"' EXIT
./step.sh $G vol-$n-N sh -c "echo N > $P/svc_reply_tx_volatile" || exit 1
export EXP_REPLY_TX_VOLATILE=N
[ "$(cat $P/svc_reply_tx_volatile)" = N ] || { say "svc_reply_tx_volatile not N"; exit 1; }
mkdir -p $G/s0-$n
cat /sys/kernel/debug/nfsd/rtc_stats > $G/s0-$n/rtc_stats.before
cat $P/svc_reply_recycle_stats > $G/s0-$n/recycle.before; cat $P/svc_reply_tx_volatile_stats > $G/s0-$n/volatile.before
echo 1 > $P/svc_s0_stats
$R/segs.sh $G/segs-$n $L/t2-r$n/run/wire-sec.tsv > $G/segs-$n.log 2>&1 &
L=$L $R/rtcsnap.sh $n > $G/rtcsnap-$n.log 2>&1 &
../FLAMEGRAPH/186-read-pass-profile/frame.sh $n > $G/frame-$n.log 2>&1
sleep 15; kill $(jobs -p) 2> /dev/null
wait
echo 0 > $P/svc_s0_stats
cat /sys/kernel/debug/nfsd/rtc_stats > $G/s0-$n/rtc_stats.after
cat $P/svc_reply_recycle_stats > $G/s0-$n/recycle.after; cat $P/svc_reply_tx_volatile_stats > $G/s0-$n/volatile.after
say "t2-r$n N, S-0 counters on: $(grep 'check:' $G/frame-$n.log | sed 's/.*check: //')"
say "t2-r$n: $(grep ' DMA ' $G/frame-$n.log | sed 's/^t2-r[0-9]*: //')"
say "t2-r$n S-0 drain counters, after minus before:"
paste <(grep -E '^drain_' $G/s0-$n/rtc_stats.before) <(grep -E '^drain_' $G/s0-$n/rtc_stats.after) | awk '{printf "    %s %d\n", $1, $4 - $2}'
say "t2-r$n segments a 256 KiB command:"; sed 's/^/    /' $G/segs-$n/segs-summary.txt 2>/dev/null
say "t2-r$n placement:"; sed 's/^/    /' $L/t2-r$n/rtcsnap/summary.txt 2>/dev/null
say "t2-r$n recycle: before $(cat $G/s0-$n/recycle.before) | after $(cat $G/s0-$n/recycle.after)"
keep t2-r$n passes-268 || say "copy of t2-r$n to the client failed"
say "passes268f done"
