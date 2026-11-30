#!/bin/bash
# profile-net.sh <n>: FLAMEGRAPH round 165, the server's network stack by
# path and step (Mike, 20 November: "profile the server's network stack
# cost next").  Round 160's profile.sh run (8 s of perf record -a -g at
# 999 Hz from the load's eighth second, its READs counted over the same
# 8 s, the stage table), then netstages.awk on the same samples:
# $L/t2-r<n>/netstages.txt and net-leaves.txt.
cd /home/serviceadmin/snitm/kernel/linux/NFSD_TCP_WRITE_ZEROCOPY/xeu-rig || exit 1
. ./common.sh
n=${1:?profile-net.sh <n>}; P=../FLAMEGRAPH/165-server-net
../FLAMEGRAPH/160-read-cost/profile.sh $n; rc=$?
R=$(awk '{print $2}' $L/t2-r$n/prof-window.txt)
# perf names module code from /proc/kallsyms (--kallsyms): the record is
# taken with -N, so it holds no build-ids, and without them perf gave xeu
# raw addresses and misnamed nfsd's and sunrpc's (FLAMEGRAPH round 177,
# t2-r1482).  Right only while no module is reloaded between the record
# and this script, as here.
perf script --kallsyms=/proc/kallsyms -i /dev/shm/zc-s160-$n.data -F comm,cpu,ip,sym 2>/dev/null | awk -v reads=$R -v hz=999 -v out=$L/t2-r$n -f $P/netstages.awk > $L/t2-r$n/netstages.txt
cat $L/t2-r$n/netstages.txt
exit $rc
