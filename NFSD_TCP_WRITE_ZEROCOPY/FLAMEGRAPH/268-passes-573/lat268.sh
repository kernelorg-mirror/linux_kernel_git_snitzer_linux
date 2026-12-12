#!/bin/bash
# lat268.sh <run>: FLAMEGRAPH round 268, eleventh part (Mike, 12
# December: "time each NVMe command under NFS vs drives alone").
# 1. t2-r<run>: a framed READ (frame.sh) at the settled setting
#    (svc_reply_tx_volatile N, 16 jobs a port), lat.sh beside it.
# 2. contrast-268c: contrast.sh fio, the eight drives read locally, one
#    reader a drive 16 deep at 1 MiB, lat.sh beside it.
# Logs in $L (/dev/shm/zc-run-logs), copied to the client.
set -u
X=/home/serviceadmin/snitm/kernel/linux/NFSD_TCP_WRITE_ZEROCOPY/xeu-rig; cd "$X" || exit 1
export L=${L:-/dev/shm/zc-run-logs}
. ./common.sh > /dev/null 2>&1
R=../FLAMEGRAPH/268-passes-573
G=$L/passes-268; mkdir -p $G
say() { echo "$(date +%T) $*"; }
keep() { tar -C $L -cf - "$@" | $SSHC "mkdir -p /var/tmp/tardis2-runlogs && tar -C /var/tmp/tardis2-runlogs -xf -"; }
n=${1:?run}
[ -e $L/t2-r$n ] && { say "t2-r$n exists"; exit 1; }
[ -e $L/contrast-268c ] && { say "contrast-268c exists"; exit 1; }
[ "$(cat /sys/module/sunrpc/parameters/svc_reply_tx_volatile)" = N ] || { say "svc_reply_tx_volatile is not N"; exit 1; }

$R/lat.sh $G/lat-$n > $G/lat-$n.log 2>&1 & lp=$!
../FLAMEGRAPH/186-read-pass-profile/frame.sh $n > $G/frame-$n.log 2>&1
sleep 15; kill $lp 2> /dev/null; wait
say "t2-r$n NFS READ: $(grep -m1 'check:' $G/frame-$n.log | sed 's/.*check: //')"
say "t2-r$n: $(grep ' DMA ' $G/frame-$n.log | sed 's/^t2-r[0-9]*: //')"
say "t2-r$n each 256 KiB command:"; sed 's/^/    /' $G/lat-$n/lat-summary.txt 2>/dev/null || cat $G/lat-$n.log
keep t2-r$n passes-268 || say "copy of t2-r$n to the client failed"
sleep 30

[ "$(ss -Htn state established '( sport = :2049 )' | wc -l)" = 0 ] || { say "an NFS client is connected"; exit 1; }
$R/lat.sh $G/lat-268c > $G/lat-268c.log 2>&1 & lp=$!
LOGDIR=$L ../FLAMEGRAPH/104-rx-cpus/contrast.sh 268c fio > $G/contrast-268c.log 2>&1
sleep 15; kill $lp 2> /dev/null; wait
say "drives alone: $(tail -1 $G/contrast-268c.log)"
say "contrast-268c each 256 KiB command:"; sed 's/^/    /' $G/lat-268c/lat-summary.txt 2>/dev/null || cat $G/lat-268c.log
keep contrast-268c passes-268 || say "copy of contrast-268c to the client failed"
say "lat268 done"
