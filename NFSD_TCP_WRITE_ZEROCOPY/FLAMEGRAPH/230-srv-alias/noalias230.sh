#!/bin/bash
# noalias230.sh: FLAMEGRAPH round 230, the contrast (Mike, 30 November:
# "yes, also run IOPS with SRV_ALIAS=0 for contrast").  Waits for
# alias230.sh's "alias230 all done" line, then one IOPS run at
# settled-iops.sh with SRV_ALIAS=0 and NCONN=48: a port's four mounts on
# one server address share 48 connections, 96 in all, the same count as
# the settled SRV_ALIAS=1 at nconnect 12, so only the sharing changes
# (eight rpc_clnts to two).  As round 117's t2-r1001.
cd /home/serviceadmin/snitm/kernel/linux/NFSD_TCP_WRITE_ZEROCOPY/xeu-rig || exit 1
. ./common.sh > /dev/null 2>&1
G=$L/alias-230; mkdir -p $G
say() { echo "$(date +%T) $*"; }
until grep -q 'alias230 all done' $L/alias230.out 2>/dev/null; do sleep 10; done
n=$(ls -d $L/t2-r[0-9]* 2>/dev/null | sed 's/.*t2-r//' | grep -E '^[0-9]+$' | sort -n | tail -1); n=$((n + 1))
[ -e $L/t2-r$n ] && { say "t2-r$n exists"; exit 1; }
SRV_ALIAS=0 NCONN=48 ./step.sh $G iops-$n ./settled-iops.sh run ../FLAMEGRAPH/108-4k-randread/nfs4k.sh $n:96 > $G/t2-r$n.log 2>&1
say "IOPS, settled-iops.sh with SRV_ALIAS=0 NCONN=48, t2-r$n: $(grep -E "t2-r$n 4k" $G/t2-r$n.log | tail -1)"
./settled.sh audit rest 2>&1 | tail -1
say "noalias230 all done"
