#!/bin/bash
# d2c-205.sh: FLAMEGRAPH round 205, after fill-205.sh (Mike, 27 November:
# "yes, run d2c.bt at N and Y after the IOPS runs").  On AEE2 a READ pass
# at Y reads at about 1.01 a byte sent against N's 1.2, and 2.6 GB/s
# slower with more of the drives' reads in flight: is each drive command
# slower when its DMA lands on lines still in the system cache?  Waits for
# fill-205.sh's own "all done" line, then:
#   t2-r1796  round 201's d2c.bt at N on AEE2 (each READ command's time
#             on the drive, from its issue to its completion)
#   t2-r1797  the same at Y
#   swap      build 552's own sunrpc back (85CE): updates/sunrpc.ko out
#   t2-r1798  take-age.bt at Y on 85CE: the age at the take before the
#             move at the fill, which t2-r1786 did not trace
set -u
X=/home/serviceadmin/snitm/kernel/linux/NFSD_TCP_WRITE_ZEROCOPY/xeu-rig; cd "$X" || exit 1
. ./common.sh > /dev/null 2>&1
H=$(cd ../FLAMEGRAPH/205-tx-volatile && pwd)
D2C=$(cd ../FLAMEGRAPH/201-tsq-128k && pwd)/d2c.bt
LD=$L/fill-205
NEW=AEE21D4BDA36367A876E903 OLD=85CEBC69F9D9B2FC91634A0
say() { echo "$(date +%T) $*"; }
until grep -q 'fill-205 all done' $L/fill-205.log; do sleep 10; done
say "fill-205 is done"
for n in 1796 1797 1798; do [ -e $L/t2-r$n ] && { say "t2-r$n exists"; exit 1; }; done

say "t2-r1796: d2c at N on $NEW"
BT=$D2C SRCV=$NEW VOL=N "$H/trace-lifo.sh" 1796 || { say "t2-r1796 failed"; exit 1; }
say "t2-r1797: d2c at Y on $NEW"
BT=$D2C SRCV=$NEW VOL=Y "$H/trace-lifo.sh" 1797 || { say "t2-r1797 failed"; exit 1; }

say "swap: build 552's own sunrpc back"
U=/lib/modules/$(uname -r)/updates
./step.sh $LD unswap-rm rm -f $U/sunrpc.ko
./step.sh $LD unswap-depmod depmod -a
SUNRPC_KO=none ./step.sh $LD unswap ./swap-sunrpc.sh || { say "swap back failed: $(cat /sys/module/sunrpc/srcversion)"; exit 1; }
[ "$(cat /sys/module/sunrpc/srcversion)" = $OLD ] || { say "sunrpc is $(cat /sys/module/sunrpc/srcversion), not $OLD"; exit 1; }
./settled.sh apply 2>&1 | tail -1 | grep -q 'the settled setting' || { say "not settled after the swap"; exit 1; }
for d in 192.168.1.106 192.168.0.106; do ping -c3 -W2 $d > /dev/null || { say "$d does not answer"; exit 1; }; done
say "sunrpc $(cat /sys/module/sunrpc/srcversion), updates/ $(ls -A $U | wc -l) files, the settled setting, both ports answer"

say "t2-r1798: take-age at Y on $OLD"
BT=take-age.bt SRCV=$OLD VOL=Y "$H/trace-lifo.sh" 1798 || { say "t2-r1798 failed"; exit 1; }
say "d2c-205 all done"
