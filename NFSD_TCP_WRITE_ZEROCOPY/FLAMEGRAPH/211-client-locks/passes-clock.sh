#!/bin/bash
# passes-clock.sh: FLAMEGRAPH round 211, the clock's passes (Mike, 28
# November: "then run the WRITE and READ passes on it").  The client on K
# (/root/zc-ckern/HK, nfs 36757E32D3419F98532CEED, b15d858f0e062's clock), the
# WRITE pass (t2-r1882) and the READ pass (t2-r1883), each run once more
# on a RERUN, then the client back on its updates/ stack.
cd /home/serviceadmin/snitm/kernel/linux/NFSD_TCP_WRITE_ZEROCOPY/xeu-rig || exit 1
. ./common.sh > /dev/null 2>&1
say() { echo "$(date +%T) $*"; }
for n in 1882 1883 1884 1885; do [ -e $L/t2-r$n ] && { say "t2-r$n exists"; exit 1; }; done
NFSM='sunrpc nfsv3 nfsv4 nfs_layout_flexfiles rpcsec_gss_krb5 rpcrdma'
say "arm K: $($SSHC "NFSM='$NFSM' /root/zc-csunrpc/cswap131.sh /root/zc-ckern/HK/root/ 2>&1 | tail -1"); client nfs $($SSHC cat /sys/module/nfs/srcversion)"
[ "$($SSHC cat /sys/module/nfs/srcversion)" = 36757E32D3419F98532CEED ] || { say "the client is not on K"; exit 1; }
w=$(./write-check.sh 1882 2>&1 | grep 'write check' | tail -1); say "K: the WRITE pass t2-r1882: $w"
case "$w" in *RERUN*) say "K: the WRITE pass again t2-r1884: $(./write-check.sh 1884 2>&1 | grep 'write check' | tail -1)" ;; esac
r=$(./read-check.sh 1883 2>&1 | grep 'read check' | tail -1); say "K: the READ pass t2-r1883: $r"
case "$r" in *RERUN*) say "K: the READ pass again t2-r1885: $(./read-check.sh 1885 2>&1 | grep 'read check' | tail -1)" ;; esac
say "arm B: $($SSHC "NFSM='$NFSM' /root/zc-csunrpc/cswap131.sh stock 2>&1 | tail -1"); client nfs $($SSHC cat /sys/module/nfs/srcversion)"
./settled.sh audit rest 2>&1 | tail -1
say "passes-clock all done"
