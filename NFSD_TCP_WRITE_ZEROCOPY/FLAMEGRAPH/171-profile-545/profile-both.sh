#!/bin/bash
# profile-both.sh: FLAMEGRAPH round 171, the server and the client
# profiled on build 545 (Mike, 20 November: "profile the client and
# server to see what next round should be ... using IOPS method").  Two
# settled-iops.sh runs of nfs4k.sh at iodepth 96, one after the other so
# that neither host's perf record is in the other's figure: t2-r1283,
# round 165's profile-net.sh on the server (round 160's stage table and
# the network by path), then t2-r1284, round 161's profile-client.sh.
cd /home/serviceadmin/snitm/kernel/linux/NFSD_TCP_WRITE_ZEROCOPY/xeu-rig || exit 1
. ./common.sh > /dev/null 2>&1
say() { echo "$(date +%T) $*"; }
for n in 1283 1284; do [ -e $L/t2-r$n ] && { say "t2-r$n exists"; exit 1; }; done
say "server sunrpc $(cat /sys/module/sunrpc/srcversion), client sunrpc $($SSHC cat /sys/module/sunrpc/srcversion)"
../FLAMEGRAPH/165-server-net/profile-net.sh 1283 > $L/t2-r1283.prof.log 2>&1; say "t2-r1283 server profile exit $?"
./settled.sh audit rest 2>&1 | tail -1
../FLAMEGRAPH/161-client-cost/profile-client.sh 1284 > $L/t2-r1284.prof.log 2>&1; say "t2-r1284 client profile exit $?"
./settled.sh audit rest 2>&1 | tail -1
say "profiles all done"
