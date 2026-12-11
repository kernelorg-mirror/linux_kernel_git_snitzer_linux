#!/bin/bash
# both268.sh: FLAMEGRAPH round 268, fifth part (Mike, 11 December: "yes,
# run contrast.sh both"): round 104's contrast.sh both as contrast-268b,
# the eight drives read locally (fio, 1 MiB, one reader 16 deep) while
# both ports send with iperf3 -Z (16 streams each), no NFS, with cmds.sh
# counting the drives' commands over 10 s of it.  Logs in $L
# (/dev/shm/zc-run-logs), copied to the client's /var/tmp/tardis2-runlogs.
set -u
X=/home/serviceadmin/snitm/kernel/linux/NFSD_TCP_WRITE_ZEROCOPY/xeu-rig; cd "$X" || exit 1
export L=${L:-/dev/shm/zc-run-logs}
. ./common.sh > /dev/null 2>&1
R=../FLAMEGRAPH/268-passes-573
G=$L/passes-268; mkdir -p $G
say() { echo "$(date +%T) $*"; }
[ -e $L/contrast-268b ] && { say "contrast-268b exists"; exit 1; }
$R/cmds.sh $L/contrast-268b/cmds - 14 > $G/cmds-268b.log 2>&1 &
LOGDIR=$L ../FLAMEGRAPH/104-rx-cpus/contrast.sh 268b both > $G/contrast-268b.log 2>&1
wait
say "drives and wire together: $(tail -1 $G/contrast-268b.log)"
sed 's/^/    /' $L/contrast-268b/cmds/cmds.txt
grep -E 'GB/s|busy' $L/contrast-268b/iperf.out | sed 's/^/    iperf: /' | head -8
tar -C $L -cf - contrast-268b passes-268 | $SSHC "mkdir -p /var/tmp/tardis2-runlogs && tar -C /var/tmp/tardis2-runlogs -xf -" || say "copy to the client failed"
say "both268 done; $(./settled.sh audit rest 2>&1 | tail -1)"
