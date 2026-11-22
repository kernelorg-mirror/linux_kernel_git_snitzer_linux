#!/bin/bash
# iops-aac8.sh: FLAMEGRAPH round 177, does sunrpc AAC8... with nfsd
# FDC9... read 3.75 to 3.81 M IOPS on this boot? (Mike, 22 November:
# "make quick work on determining if sunrpc AAC8 with nfsd FDC9 are good
# for 3.75-3.81 IOPS and then that calls into question commit
# 8f01273f6cefd as regression point").  Three runs of round 174's iops.sh,
# t2-r1397 to r1399, on the modules round 176's ab-parked.sh left loaded
# (AAC8 and FDC9 in updates/, t2-r1396 read 3.70 on them), no swap.
cd /home/serviceadmin/snitm/kernel/linux/NFSD_TCP_WRITE_ZEROCOPY/xeu-rig || exit 1
. ./common.sh > /dev/null 2>&1
say() { echo "$(date +%T) $*"; }
[ "$(cat /sys/module/sunrpc/srcversion)" = AAC8D247BDF5AB573764F3A ] || { say "sunrpc $(cat /sys/module/sunrpc/srcversion), not AAC8"; exit 1; }
[ "$(cat /sys/module/nfsd/srcversion)" = FDC929E3275B75DD934AAAC ] || { say "nfsd $(cat /sys/module/nfsd/srcversion), not FDC9"; exit 1; }
say "$(./settled.sh audit rest 2>&1 | tail -1)"
for n in 1397 1398 1399; do ../FLAMEGRAPH/174-kernel-ee747d2/iops.sh $n; done
say "iops-aac8 all done"
