#!/bin/bash
# passes-lob.sh: FLAMEGRAPH round 201, step 2 (Mike, 26 November: "yes,
# run WRITE and IOPS at 128K, then settle it").  With
# net.ipv4.tcp_limit_output_bytes at 128 KiB (EXP_TCP_LOB=131072): a
# write-check.sh pass (t2-r1731) and two settled-iops runs of nfs4k.sh at
# iodepth 96 (t2-r1732, r1733; settled-iops.sh holds 1 MiB for its own
# runs, round 126, and EXP_TCP_LOB given overrides it).  settled.sh
# apply puts the settled value back after each and on any exit.
set -u
X=/home/serviceadmin/snitm/kernel/linux/NFSD_TCP_WRITE_ZEROCOPY/xeu-rig; cd "$X" || exit 1
. ./common.sh > /dev/null 2>&1
say() { echo "$(date +%T) $*"; }
for n in 1731 1732 1733; do [ -e $L/t2-r$n ] && { say "t2-r$n exists"; exit 1; }; done
[ "$(ss -Htn state established '( sport = :2049 )' | wc -l)" = 0 ] || { say "a client is connected"; exit 1; }
[ "$(cat /sys/module/sunrpc/srcversion)" = EF5C4F276ACB7ADF5A4CCA3 ] || { say "sunrpc is not EF5C"; exit 1; }
./settled.sh audit rest 2>&1 | tail -1 | grep -q 'the settled setting' || { say "not settled"; exit 1; }
trap 'env -u EXP_TCP_LOB ./settled.sh apply > /dev/null 2>&1; say "on exit: $(./settled.sh audit rest 2>&1 | tail -1), tcp_limit_output_bytes $(sysctl -n net.ipv4.tcp_limit_output_bytes)"' EXIT
lob() { for i in $(seq 3000); do [ -f $L/t2-r$1/run/wire-sec.tsv ] && [ $(wc -l < $L/t2-r$1/run/wire-sec.tsv) -ge 6 ] && break; sleep 0.2; done; sysctl -n net.ipv4.tcp_limit_output_bytes > $L/t2-r$1/lob-during.txt; }
export EXP_TCP_LOB=131072
lob 1731 & ./write-check.sh 1731 | grep 'check:'; wait
say "t2-r1731: tcp_limit_output_bytes during the load $(cat $L/t2-r1731/lob-during.txt)"
for n in 1732 1733; do
	lob $n &
	./settled-iops.sh run ../FLAMEGRAPH/108-4k-randread/nfs4k.sh $n:96 2>&1 | grep 'M IOPS'
	wait
	say "t2-r$n: tcp_limit_output_bytes during the load $(cat $L/t2-r$n/lob-during.txt 2>/dev/null)"
done
say "passes-lob all done"
