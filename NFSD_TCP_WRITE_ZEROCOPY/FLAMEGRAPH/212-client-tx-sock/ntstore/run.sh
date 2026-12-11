#!/bin/bash
# run.sh: FLAMEGRAPH round 212, ntstore.c on the client, idle (no run on
# the rig), pinned to CPU 10 and then CPU 34 (one on each socket), built
# there with gcc -O2 -mavx512f.  Into /var/tmp/zc-run-logs/ntstore-212.txt.
cd /home/serviceadmin/snitm/kernel/linux/NFSD_TCP_WRITE_ZEROCOPY/xeu-rig || exit 1
. ./common.sh > /dev/null 2>&1
$SSHC "mkdir -p /root/zc-ntstore && cat > /root/zc-ntstore/ntstore.c" < ../FLAMEGRAPH/212-client-tx-sock/ntstore/ntstore.c
$SSHC "cd /root/zc-ntstore && gcc -O2 -mavx512f -Wall -o ntstore ntstore.c && for c in 10 34; do ./ntstore \$c 200000; done"
