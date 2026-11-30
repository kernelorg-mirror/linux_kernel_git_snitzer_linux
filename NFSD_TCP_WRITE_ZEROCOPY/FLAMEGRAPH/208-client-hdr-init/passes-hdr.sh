#!/bin/bash
# passes-hdr.sh: FLAMEGRAPH round 208, change 1's passes (Mike, 28
# November: "after the 2nd "change 1" completes, skip the 3rd pair, the
# change is super minimal.. Just keep it and move on to WRITE and READ
# pass").  ab-hdr.sh was stopped while t2-r1856 (H) ran; this waits for
# its step to end, then on H the WRITE pass (t2-r1857) and the READ pass
# (t2-r1858), and puts the client back on its updates/ stack.
cd /home/serviceadmin/snitm/kernel/linux/NFSD_TCP_WRITE_ZEROCOPY/xeu-rig || exit 1
. ./common.sh > /dev/null 2>&1
G=/var/tmp/zc-run-logs/ab-hdr-208
say() { echo "$(date +%T) $*"; }
for n in 1857 1858; do [ -e $L/t2-r$n ] && { say "t2-r$n exists"; exit 1; }; done
until grep -q 'hdr-1856: done' $G/steps.log; do sleep 10; done
say "$(grep -E 't2-r1856 ' $G/t2-r1856.log | tail -1 | cut -d' ' -f2-)"
[ "$($SSHC cat /sys/module/nfs/srcversion)" = 3CA0F76EBA5CA58A299C280 ] || { say "the client is not on H"; exit 1; }
say "H: the WRITE pass t2-r1857: $(./write-check.sh 1857 2>&1 | grep 'write check' | tail -1)"
say "H: the READ pass t2-r1858: $(./read-check.sh 1858 2>&1 | grep 'read check' | tail -1)"
NFSM='sunrpc nfsv3 nfsv4 nfs_layout_flexfiles rpcsec_gss_krb5 rpcrdma'
say "arm B: $($SSHC "NFSM='$NFSM' /root/zc-csunrpc/cswap131.sh stock 2>&1 | tail -1"); client nfs $($SSHC cat /sys/module/nfs/srcversion)"
./settled.sh audit rest 2>&1 | tail -1
say "passes-hdr all done"
