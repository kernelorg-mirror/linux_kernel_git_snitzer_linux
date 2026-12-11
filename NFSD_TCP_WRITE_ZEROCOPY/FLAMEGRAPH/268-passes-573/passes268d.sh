#!/bin/bash
# passes268d.sh <run>: FLAMEGRAPH round 268, fourth part (Mike, 11
# December: "yes, run both: commands per byte and drives alone").
# 1. A READ pass (read-check.sh, t2-r<run>) with cmds.sh counting the
#    drives' read commands and their sizes over 10 s at full rate.
# 2. The drives alone: round 104's contrast.sh fio (each drive read
#    locally, direct, 1 MiB, one reader 16 deep, no NFS client) as
#    contrast-268a, cmds.sh over 10 s of it, against round 266's
#    contrast-565a 104.69 GB/s.
# Logs go to $L (/dev/shm/zc-run-logs) and to the client's
# /var/tmp/tardis2-runlogs.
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
[ -e $L/contrast-268a ] && { say "contrast-268a exists"; exit 1; }
$R/cmds.sh $L/t2-r$n/cmds $L/t2-r$n/run/wire-sec.tsv > $G/cmds-$n.log 2>&1 &
./read-check.sh $n > $G/read-$n.log 2>&1
wait
say "READ t2-r$n: $(grep -E 'PASS|RERUN|FAIL' $G/read-$n.log | tail -1 | sed 's/^[0-9:]* //' | cut -c1-200)"
sed 's/^/    /' $L/t2-r$n/cmds/cmds.txt
keep t2-r$n passes-268 || say "copy of t2-r$n to the client failed"
sleep 30
$R/cmds.sh $L/contrast-268a/cmds - 8 > $G/cmds-268a.log 2>&1 &
LOGDIR=$L ../FLAMEGRAPH/104-rx-cpus/contrast.sh 268a fio > $G/contrast-268a.log 2>&1
wait
say "drives alone: $(tail -1 $G/contrast-268a.log)"
sed 's/^/    /' $L/contrast-268a/cmds/cmds.txt
keep contrast-268a passes-268 || say "copy of contrast-268a to the client failed"
say "passes268d all done; $(./settled.sh audit rest 2>&1 | tail -1)"
