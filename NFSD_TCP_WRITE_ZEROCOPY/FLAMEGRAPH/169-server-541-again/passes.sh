#!/bin/bash
# passes.sh: FLAMEGRAPH round 169, the server on build 541 again after six
# boots of build 545 lost a port (Mike, 20 November: "run the passes").
# The stacks are round 168's: the server build 541 with the old stack in
# updates/ (sunrpc FF8835E8473FBC55068D0B9, nfsd 78F201D2B9A190D3A538FA9),
# the client build 545 with the tip's 17 modules (sunrpc
# 3CECD056E5F3BA0A42D7359).  The WRITE pass (t2-r1276), the READ pass
# (t2-r1277), one IOPS run at settled-iops.sh (t2-r1278).
cd /home/serviceadmin/snitm/kernel/linux/NFSD_TCP_WRITE_ZEROCOPY/xeu-rig || exit 1
. ./common.sh > /dev/null 2>&1
G=/var/tmp/zc-run-logs/541
say() { echo "$(date +%T) $*"; }
for n in 1276 1277 1278; do [ -e $L/t2-r$n ] && { say "t2-r$n exists"; exit 1; }; done
say "server sunrpc $(cat /sys/module/sunrpc/srcversion), kernel $(uname -r)"
say "client sunrpc $($SSHC cat /sys/module/sunrpc/srcversion), kernel $($SSHC uname -r)"
say "the WRITE pass t2-r1276: $(./write-check.sh 1276 2>&1 | grep 'write check' | tail -1)"
say "the READ pass t2-r1277: $(./read-check.sh 1277 2>&1 | grep 'read check' | tail -1)"
./step.sh $G s541-1278 ./settled-iops.sh run ../FLAMEGRAPH/108-4k-randread/nfs4k.sh 1278:96 > $G/t2-r1278.log 2>&1
line=$(grep -E "t2-r1278 " $G/t2-r1278.log | tail -1)
say "$(echo "$line" | cut -d' ' -f2-)"
echo "$line" | awk '{ for (i = 1; i <= NF; i++) { if ($i == "IOPS") m = $(i - 2); if ($i == "busy") { k++; if (k == 1) s = $(i + 1); if (k == 2) c = $(i + 1) } } sub("%", "", s); sub("%", "", c); printf "t2-r1278: server %.2f us, client %.2f us of CPU a READ\n", s / 100 * 64 / m, c / 100 * 48 / m }'
./settled.sh audit rest 2>&1 | tail -1
say "passes all done"
