#!/bin/bash
# iops-fhreal.sh: FLAMEGRAPH round 175, the nfsd with "NFSD: Raise a
# kworker's real cred for a decode once, not per kworker" in updates/ and
# IOPS runs on it (Mike, 21 November: "yes, install the new nfsd in
# updates/ and run IOPS").  The nfsd is build-nfsd.sh's from the tip
# (/var/tmp/zc-run-logs/nfsd-175-fhreal, srcversion FDC929E3275B75DD934AAAC,
# the borrow suite linked in as in 9D4F...; KUnit is disabled at boot, so
# loading it runs no suite).  updates/'s nfsd.ko before it is kept as
# $LD/nfsd.ko.9D4F.  Through step.sh: the stack put in with swap-sunrpc.sh
# STACK= (updates/'s sunrpc.ko, the new nfsd.ko), settled.sh apply.  Then
# profile-y.sh's six profile runs on it, t2-r1368 to r1373, each with its
# replies a pass, connections and prepare_creds()/put_cred_rcu() beside
# its rate, against t2-r1362 to r1367 on 9D4F...; then the WRITE and READ
# passes, t2-r1374 and r1375.  The nfsd is left in updates/.
set -u
X=/home/serviceadmin/snitm/kernel/linux/NFSD_TCP_WRITE_ZEROCOPY/xeu-rig; cd "$X" || exit 1
. ./common.sh > /dev/null 2>&1
LD=/var/tmp/zc-run-logs/iops-fhreal-175; mkdir -p $LD
U=/lib/modules/$(uname -r)/updates
NEW=/var/tmp/zc-run-logs/nfsd-175-fhreal/nfsd/nfsd.ko; SV=FDC929E3275B75DD934AAAC
S=$LD/stack
st() { ./step.sh $LD "$@"; }
say() { echo "$(date +%T) $*"; }
for n in $(seq 1368 1375); do [ -e $L/t2-r$n ] && { say "t2-r$n exists"; exit 1; }; done
[ "$(modinfo -F srcversion $NEW)" = $SV ] || { say "$NEW is not $SV"; exit 1; }
[ "$(cat /sys/kernel/kexec_crash_loaded)" = 1 ] || { say "kdump not armed"; exit 1; }
[ "$(ss -Htn state established '( sport = :2049 )' | wc -l)" = 0 ] || { say "a client is connected"; exit 1; }
[ "$(modinfo -F srcversion $U/sunrpc.ko)" = AAC8D247BDF5AB573764F3A ] || { say "updates/'s sunrpc is not AAC8..."; exit 1; }
[ -e $LD/nfsd.ko.9D4F ] || cp $U/nfsd.ko $LD/nfsd.ko.9D4F
rm -rf $S; mkdir -p $S; cp $U/sunrpc.ko $NEW $S/
sync
st install env STACK=$S SUNRPC_KO=none ./swap-sunrpc.sh
st settled ./settled.sh apply
[ "$(cat /sys/module/nfsd/srcversion)" = $SV ] || { say "nfsd $(cat /sys/module/nfsd/srcversion) is running, not $SV"; exit 1; }
[ "$(cat /sys/module/sunrpc/srcversion)" = AAC8D247BDF5AB573764F3A ] || { say "sunrpc $(cat /sys/module/sunrpc/srcversion)"; exit 1; }
say "installed: nfsd $(cat /sys/module/nfsd/srcversion), sunrpc $(cat /sys/module/sunrpc/srcversion); $(./settled.sh audit rest 2>&1 | tail -1)"
NFSD_SV=$SV ../FLAMEGRAPH/175-xfs-ilock/profile-y.sh 1368 6
say "the WRITE pass t2-r1374: $(./write-check.sh 1374 2>&1 | grep 'write check' | tail -1)"
say "the READ pass t2-r1375: $(./read-check.sh 1375 2>&1 | grep 'read check' | tail -1)"
say "after: nfsd $(cat /sys/module/nfsd/srcversion); $(./settled.sh audit rest 2>&1 | tail -1)"
say "iops-fhreal all done"
