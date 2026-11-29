#!/bin/bash
# base213.sh: FLAMEGRAPH round 213, the IOPS base on the client's build
# 554 (Mike, 29 November: "run 3 IOPS passes, and a profile IOPS pass
# for client and server, focus for next round is to get IOPS up to 4.5M
# consistently").  The client booted build 554 (the tip at ee74e02f9fee3
# pushed to hs-gitlab, built by Mike), nothing in its updates/; the
# server stays on build 553 with its own modules.  settled.sh still holds
# the client to build 545, so EXP_CLI_KERNEL holds these runs to 554.
# Three settled-iops.sh runs of nfs4k.sh at iodepth 96 (t2-r1904 to
# r1906), then round 165's profile-net.sh on the server (t2-r1907), then
# round 161's profile-client.sh (t2-r1908), one after the other so that
# neither host's perf record is in the other's figure.
cd /home/serviceadmin/snitm/kernel/linux/NFSD_TCP_WRITE_ZEROCOPY/xeu-rig || exit 1
. ./common.sh > /dev/null 2>&1
export EXP_CLI_KERNEL=7.3.3-16.hs.554.canary.el9.x86_64
G=/var/tmp/zc-run-logs/base-213; mkdir -p $G
say() { echo "$(date +%T) $*"; }
for n in $(seq 1904 1908); do [ -e $L/t2-r$n ] && { say "t2-r$n exists"; exit 1; }; done
say "server $(uname -r) sunrpc $(cat /sys/module/sunrpc/srcversion) nfsd $(cat /sys/module/nfsd/srcversion); client $($SSHC 'echo $(uname -r) sunrpc $(cat /sys/module/sunrpc/srcversion)')"
cpu() { echo "$1" | awk -v n=$2 '{ for (i = 1; i <= NF; i++) { if ($i == "IOPS") m = $(i - 2); if ($i == "busy") { k++; if (k == 1) s = $(i + 1); if (k == 2) c = $(i + 1) } } sub("%", "", s); sub("%", "", c); printf "t2-r%s: server %.2f us, client %.2f us of CPU a READ\n", n, s / 100 * 64 / m, c / 100 * 48 / m }'; }
for n in 1904 1905 1906; do
	./step.sh $G iops-$n ./settled-iops.sh run ../FLAMEGRAPH/108-4k-randread/nfs4k.sh $n:96 > $G/t2-r$n.log 2>&1
	line=$(grep -E "t2-r$n " $G/t2-r$n.log | tail -1); say "$(echo "$line" | cut -d' ' -f2-)"; cpu "$line" $n
done
./step.sh $G sprof-1907 ../FLAMEGRAPH/165-server-net/profile-net.sh 1907 > $G/t2-r1907.log 2>&1
line=$(grep -E "t2-r1907 " $G/t2-r1907.log | tail -1); say "server profile: $(echo "$line" | cut -d' ' -f2-)"; cpu "$line" 1907
./settled.sh audit rest 2>&1 | tail -1
./step.sh $G cprof-1908 ../FLAMEGRAPH/161-client-cost/profile-client.sh 1908 > $G/t2-r1908.log 2>&1
line=$(grep -E "t2-r1908 " $G/t2-r1908.log | tail -1); say "client profile: $(echo "$line" | cut -d' ' -f2-)"; cpu "$line" 1908
./settled.sh audit rest 2>&1 | tail -1
say "base213 all done"
