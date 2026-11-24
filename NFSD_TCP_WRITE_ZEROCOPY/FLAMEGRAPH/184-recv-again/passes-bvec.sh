#!/bin/bash
# passes-bvec.sh: FLAMEGRAPH round 184, the rtc reply batch no longer
# warning when full (Mike, 24 November: "yes, make the fix and run the
# passes").  F is round 182's stack with sunrpc EF5C (22b8071260a85 on
# 3767's source); its exports are BEBF's.  F into updates/ (one step.sh
# step, then settled.sh apply), the WRITE pass (t2-r1600) and the READ
# pass (t2-r1601), then dmesg since the swap checked for
# xdr_buf_to_bvec's overflow, which every READ pass on every sunrpc
# before it logged once.  F stays in updates/ until Mike decides.
set -u
X=/home/serviceadmin/snitm/kernel/linux/NFSD_TCP_WRITE_ZEROCOPY/xeu-rig; cd "$X" || exit 1
. ./common.sh > /dev/null 2>&1
LD=/var/tmp/zc-run-logs/passes-bvec-184; mkdir -p $LD
F=/var/tmp/zc-run-logs/sunrpc-184-bvec/stackF FSV=EF5C4F276ACB7ADF5A4CCA3 NSV=3B322B07C681FF4DDC51542
st() { ./step.sh $LD "$@"; }
say() { echo "$(date +%T) $*"; }
for n in 1600 1601; do [ -e $L/t2-r$n ] && { say "t2-r$n exists"; exit 1; }; done
[ "$(cat /sys/kernel/kexec_crash_loaded)" = 1 ] || { say "kdump not armed"; exit 1; }
[ "$(ss -Htn state established '( sport = :2049 )' | wc -l)" = 0 ] || { say "a client is connected"; exit 1; }
[ "$(modinfo -F srcversion $F/sunrpc.ko)" = $FSV ] && [ "$(modinfo -F srcversion $F/nfsd.ko)" = $NSV ] ||
	{ say "the stack is not EF5C"; exit 1; }
st install-$FSV env STACK=$F SUNRPC_KO=none ./swap-sunrpc.sh
st settled-$FSV ./settled.sh apply
[ "$(cat /sys/module/sunrpc/srcversion)" = $FSV ] && [ "$(cat /sys/module/nfsd/srcversion)" = $NSV ] ||
	{ say "running sunrpc $(cat /sys/module/sunrpc/srcversion), nfsd $(cat /sys/module/nfsd/srcversion)"; exit 1; }
./settled.sh audit rest 2>&1 | tail -1 | grep -q 'the settled setting' ||
	{ say "after the swap: $(./settled.sh audit rest 2>&1 | tail -1)"; exit 1; }
say "running sunrpc $FSV, nfsd $NSV; $(./settled.sh audit rest 2>&1 | tail -1)"
since() { dmesg | awk -v m="zc-step install-$FSV: start" 'index($0, m) {b = ""} {b = b $0 "\n"} END {printf "%s", b}'; }
say "t2-r1600: WRITE pass, sunrpc $FSV"
./write-check.sh 1600
say "t2-r1601: READ pass, sunrpc $FSV"
./read-check.sh 1601
say "t2-r1601 $(grep -E '^drives of|^server CPUs busy' $L/t2-r1601/run/summary.txt 2>/dev/null | tr '\n' ' ')"
say "bvec overflow lines since the swap: $(since | grep -c 'bio_vec array overflow')"
say "after: sunrpc $(cat /sys/module/sunrpc/srcversion), nfsd $(cat /sys/module/nfsd/srcversion); $(./settled.sh audit rest 2>&1 | tail -1)"
say "passes-bvec all done"
