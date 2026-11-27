#!/bin/bash
# fill-205.sh: FLAMEGRAPH round 205, whether the move at the fill
# (c0fe0d77d18f6, shared with the release by cddcb1d3f0335) does what it
# is for (Mike, 27 November: "Please run the traces or any other tests you
# need to run to assess how effective they are").  In turn:
#   t2-r1786  take-age.bt on build 552's own sunrpc (85CE, the move at
#             release only), a READ pass at Y: the age at the take before
#   swap      sunrpc AEE2 (built from cddcb1d3f0335 with build-sunrpc.sh
#             into /var/tmp/zc-run-logs/sunrpc-205-drain) into updates/
#   t2-r1787  stage1-verify.sh: integrity again, clean and with loss, since
#             which pages are reused has changed
#   t2-r1788  take-age.bt on AEE2, a READ pass at Y: the age at the take
#   t2-r1789  ab-volatile.sh R0=1789: framed READ passes N, Y, N, Y, the
#   ..r1795   WRITE pass and IOPS at Y, IOPS at N
# AEE2 stays in updates/ at the end; going back is swap-sunrpc.sh's.
set -u
X=/home/serviceadmin/snitm/kernel/linux/NFSD_TCP_WRITE_ZEROCOPY/xeu-rig; cd "$X" || exit 1
. ./common.sh > /dev/null 2>&1
H=$(cd ../FLAMEGRAPH/205-tx-volatile && pwd)
LD=$L/fill-205; mkdir -p $LD
NEW=AEE21D4BDA36367A876E903
say() { echo "$(date +%T) $*"; }
for n in $(seq 1786 1795); do [ -e $L/t2-r$n ] && { say "t2-r$n exists"; exit 1; }; done
[ "$(modinfo -F srcversion $L/sunrpc-205-drain/sunrpc/sunrpc.ko)" = $NEW ] || { say "the built sunrpc is not $NEW"; exit 1; }

say "step 1: t2-r1786, the age at the take on 85CE"
BT=take-age.bt "$H/trace-lifo.sh" 1786 || { say "t2-r1786 failed"; exit 1; }

say "step 2: sunrpc $NEW into updates/"
./step.sh $LD swap-$NEW ./swap-sunrpc.sh $L/sunrpc-205-drain || { say "swap failed: $(cat /sys/module/sunrpc/srcversion)"; exit 1; }
[ "$(cat /sys/module/sunrpc/srcversion)" = $NEW ] || { say "sunrpc is $(cat /sys/module/sunrpc/srcversion), not $NEW"; exit 1; }
./settled.sh apply 2>&1 | tail -1 | grep -q 'the settled setting' || { say "not settled after the swap"; exit 1; }
for d in 192.168.1.106 192.168.0.106; do ping -c3 -W2 $d > /dev/null || { say "$d does not answer"; exit 1; }; done
say "sunrpc $(cat /sys/module/sunrpc/srcversion), nfsd $(cat /sys/module/nfsd/srcversion), the settled setting, both ports answer"

say "step 3: t2-r1787, integrity on $NEW"
"$H/stage1-verify.sh" 1787 > $L/t2-r1787.log 2>&1
cat $L/t2-r1787/verify.txt
grep -q 'read-loss: fio rc=0, verify errors 0' $L/t2-r1787/verify.txt &&
	grep -q 'read-clean: fio rc=0, verify errors 0' $L/t2-r1787/verify.txt || { say "integrity failed: stopping"; exit 1; }

say "step 4: t2-r1788, the age at the take on $NEW"
BT=take-age.bt SRCV=$NEW "$H/trace-lifo.sh" 1788 || { say "t2-r1788 failed"; exit 1; }

say "step 5: the A/B on $NEW, t2-r1789 to r1795"
R0=1789 SRCV=$NEW "$H/ab-volatile.sh"
say "fill-205 all done"
