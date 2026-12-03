#!/bin/bash
# passes.sh: FLAMEGRAPH round 168, the client on build 545 with the tip's
# 17 NFS client modules in its updates/ (0474c66d0e5fc, sunrpc
# 3CECD056E5F3BA0A42D7359; Mike, 20 November: "build the latest client
# updates/ and then load the updated modules on the client.. then do a
# quick WRITE, READ and IOPS pass").  The server unchanged (build 541,
# sunrpc FF8835E8473FBC55068D0B9).  The WRITE pass (t2-r1273), the READ
# pass (t2-r1274), one IOPS run at settled-iops.sh (t2-r1275).
cd /home/serviceadmin/snitm/kernel/linux/NFSD_TCP_WRITE_ZEROCOPY/xeu-rig || exit 1
. ./common.sh > /dev/null 2>&1
G=/var/tmp/zc-run-logs/541
say() { echo "$(date +%T) $*"; }
for n in 1273 1274 1275; do [ -e $L/t2-r$n ] && { say "t2-r$n exists"; exit 1; }; done
say "client sunrpc $($SSHC cat /sys/module/sunrpc/srcversion), kernel $($SSHC uname -r)"
say "the WRITE pass t2-r1273: $(./write-check.sh 1273 2>&1 | grep 'write check' | tail -1)"
say "the READ pass t2-r1274: $(./read-check.sh 1274 2>&1 | grep 'read check' | tail -1)"
./step.sh $G c545-1275 ./settled-iops.sh run ../FLAMEGRAPH/108-4k-randread/nfs4k.sh 1275:96 > $G/t2-r1275.log 2>&1
line=$(grep -E "t2-r1275 " $G/t2-r1275.log | tail -1)
say "$(echo "$line" | cut -d' ' -f2-)"
echo "$line" | awk '{ for (i = 1; i <= NF; i++) { if ($i == "IOPS") m = $(i - 2); if ($i == "busy") { k++; if (k == 1) s = $(i + 1); if (k == 2) c = $(i + 1) } } sub("%", "", s); sub("%", "", c); printf "t2-r1275: server %.2f us, client %.2f us of CPU a READ\n", s / 100 * 64 / m, c / 100 * 48 / m }'
./settled.sh audit rest 2>&1 | tail -1
say "passes all done"
