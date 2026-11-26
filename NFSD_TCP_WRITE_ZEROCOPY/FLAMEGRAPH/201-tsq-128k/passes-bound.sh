#!/bin/bash
# passes-bound.sh: FLAMEGRAPH round 201, step 4 (Mike, 26 November: "yes,
# run WRITE and IOPS at 1.25 MiB, then settle it").  With
# svc_rtc_send_max at 1.25 MiB (EXP_RTC_SEND_MAX=1310720): a
# write-check.sh pass (t2-r1738) and two settled-iops runs of nfs4k.sh at
# iodepth 96 (t2-r1739, r1740; settled-iops.sh takes settled.sh's bound).
# settled.sh apply puts 1.5 MiB back on any exit; the bound in force is
# read back during each load.
set -u
X=/home/serviceadmin/snitm/kernel/linux/NFSD_TCP_WRITE_ZEROCOPY/xeu-rig; cd "$X" || exit 1
. ./common.sh > /dev/null 2>&1
say() { echo "$(date +%T) $*"; }
for n in 1738 1739 1740; do [ -e $L/t2-r$n ] && { say "t2-r$n exists"; exit 1; }; done
[ "$(ss -Htn state established '( sport = :2049 )' | wc -l)" = 0 ] || { say "a client is connected"; exit 1; }
[ "$(cat /sys/module/sunrpc/srcversion)" = EF5C4F276ACB7ADF5A4CCA3 ] || { say "sunrpc is not EF5C"; exit 1; }
./settled.sh audit rest 2>&1 | tail -1 | grep -q 'the settled setting' || { say "not settled"; exit 1; }
trap 'env -u EXP_RTC_SEND_MAX ./settled.sh apply > /dev/null 2>&1; say "on exit: $(./settled.sh audit rest 2>&1 | tail -1), svc_rtc_send_max $(cat /sys/module/sunrpc/parameters/svc_rtc_send_max)"' EXIT
lob() { for i in $(seq 3000); do [ -f $L/t2-r$1/run/wire-sec.tsv ] && [ $(wc -l < $L/t2-r$1/run/wire-sec.tsv) -ge 6 ] && break; sleep 0.2; done; cat /sys/module/sunrpc/parameters/svc_rtc_send_max > $L/t2-r$1/bound-during.txt; }
export EXP_RTC_SEND_MAX=1310720
lob 1738 & ./write-check.sh 1738 | grep 'check:'; wait
say "t2-r1738: svc_rtc_send_max during the load $(cat $L/t2-r1738/bound-during.txt)"
for n in 1739 1740; do
	lob $n &
	./settled-iops.sh run ../FLAMEGRAPH/108-4k-randread/nfs4k.sh $n:96 2>&1 | grep 'M IOPS'
	wait
	say "t2-r$n: svc_rtc_send_max during the load $(cat $L/t2-r$n/bound-during.txt 2>/dev/null)"
done
say "passes-bound all done"
