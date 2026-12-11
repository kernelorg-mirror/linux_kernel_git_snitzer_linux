#!/bin/bash
# passes268c.sh <first run>: FLAMEGRAPH round 268, third part: a READ
# pass framed by round 186's frame.sh (memory bytes a byte sent, against
# round 266's 0.98 to 1.00 with pages reused early), then a READ pass
# profiled by prof-read.sh.  Logs go to $L (/dev/shm/zc-run-logs: the
# root drive is failing) and are copied to the client's
# /var/tmp/tardis2-runlogs as each pass ends.
set -u
X=/home/serviceadmin/snitm/kernel/linux/NFSD_TCP_WRITE_ZEROCOPY/xeu-rig; cd "$X" || exit 1
export L=${L:-/dev/shm/zc-run-logs}
. ./common.sh > /dev/null 2>&1
G=$L/passes-268; mkdir -p $G
say() { echo "$(date +%T) $*"; }
keep() { tar -C $L -cf - "$@" | $SSHC "mkdir -p /var/tmp/tardis2-runlogs && tar -C /var/tmp/tardis2-runlogs -xf -"; }
n=${1:?first run}
for i in $n $((n + 1)); do [ -e $L/t2-r$i ] && { say "t2-r$i exists"; exit 1; }; done
[ "$(cat /sys/module/sunrpc/parameters/svc_reply_tx_volatile)" = Y ] || { say "svc_reply_tx_volatile is not Y"; exit 1; }
cp /sys/module/sunrpc/parameters/svc_reply_tx_volatile $G/volatile-$n.txt
cat /sys/module/sunrpc/parameters/svc_reply_tx_volatile_stats > $G/volatile-stats-before-$n.txt 2>/dev/null
../FLAMEGRAPH/186-read-pass-profile/frame.sh $n > $G/frame-$n.log 2>&1
cat /sys/module/sunrpc/parameters/svc_reply_tx_volatile_stats > $G/volatile-stats-after-$n.txt 2>/dev/null
say "framed READ t2-r$n: $(grep -E 'PASS|RERUN|FAIL' $G/frame-$n.log | tail -1 | sed 's/^[0-9:]* //' | cut -c1-200)"
keep t2-r$n passes-268 || say "copy of t2-r$n to the client failed"
n=$((n + 1))
./prof-read.sh $n "round 268: build 573's READ" > $G/prof-$n.log 2>&1
say "profiled READ t2-r$n: $(grep -E 'PASS|RERUN|FAIL' $G/prof-$n.log | tail -1 | sed 's/^[0-9:]* //' | cut -c1-200)"
keep t2-r$n passes-268 || say "copy of t2-r$n to the client failed"
say "passes268c all done; $(./settled.sh audit rest 2>&1 | tail -1)"
