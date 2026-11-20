#!/bin/bash
# passes.sh: FLAMEGRAPH round 170, the server on build 545 again after its
# seventh boot came up with both ports (Mike, 20 November: "please run a
# WRITE, READ and IOPS pass").
# The stacks: the server build 545 on its own modules (updates/ empty),
# the client build 545 with the tip's 17 modules (sunrpc
# 3CECD056E5F3BA0A42D7359).  The WRITE pass (t2-r1280), the READ pass
# (t2-r1281), one IOPS run at settled-iops.sh (t2-r1282).
cd /home/serviceadmin/snitm/kernel/linux/NFSD_TCP_WRITE_ZEROCOPY/xeu-rig || exit 1
. ./common.sh > /dev/null 2>&1
G=/var/tmp/zc-run-logs/545
say() { echo "$(date +%T) $*"; }
for n in 1280 1281 1282; do [ -e $L/t2-r$n ] && { say "t2-r$n exists"; exit 1; }; done
say "server sunrpc $(cat /sys/module/sunrpc/srcversion), kernel $(uname -r)"
say "client sunrpc $($SSHC cat /sys/module/sunrpc/srcversion), kernel $($SSHC uname -r)"
say "the WRITE pass t2-r1280: $(./write-check.sh 1280 2>&1 | grep 'write check' | tail -1)"
say "the READ pass t2-r1281: $(./read-check.sh 1281 2>&1 | grep 'read check' | tail -1)"
./step.sh $G s545-1282 ./settled-iops.sh run ../FLAMEGRAPH/108-4k-randread/nfs4k.sh 1282:96 > $G/t2-r1282.log 2>&1
line=$(grep -E "t2-r1282 " $G/t2-r1282.log | tail -1)
say "$(echo "$line" | cut -d' ' -f2-)"
echo "$line" | awk '{ for (i = 1; i <= NF; i++) { if ($i == "IOPS") m = $(i - 2); if ($i == "busy") { k++; if (k == 1) s = $(i + 1); if (k == 2) c = $(i + 1) } } sub("%", "", s); sub("%", "", c); printf "t2-r1282: server %.2f us, client %.2f us of CPU a READ\n", s / 100 * 64 / m, c / 100 * 48 / m }'
./settled.sh audit rest 2>&1 | tail -1
say "passes all done"
