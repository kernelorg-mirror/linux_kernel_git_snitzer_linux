#!/bin/bash
# age-w.sh <n>: FLAMEGRAPH round 196, step 2 (Mike, 25 November: "run
# step 2, the page age trace").  One write-check.sh pass on EF5C at
# WARM=5 RUNTIME=20, and from the run's sixth second 8 s of age.bt (a
# loaned page's age from sunrpc's borrow to the drive command, its
# completion, the page's return to the region and its reuse) into
# age.txt.  The probes cost the run some rate (svc_tcp_rx_borrow_segment
# fires for every segment): the pass's GB/s is not a check.
set -u
D=$(cd "$(dirname "$0")" && pwd)
X=/home/serviceadmin/snitm/kernel/linux/NFSD_TCP_WRITE_ZEROCOPY/xeu-rig; cd "$X" || exit 1
. ./common.sh > /dev/null 2>&1
n=${1:?age-w.sh <n>}; O=$L/t2-r$n
say() { echo "$(date +%T) $*"; }
[ -e $O ] && { say "t2-r$n exists"; exit 1; }
[ "$(cat /sys/module/sunrpc/srcversion)" = EF5C4F276ACB7ADF5A4CCA3 ] || { say "sunrpc is not EF5C"; exit 1; }
mkdir -p $O
(
	W=$O/run/wire-sec.tsv
	for i in $(seq 1500); do [ -f $W ] && [ $(wc -l < $W) -ge 6 ] && break; sleep 0.2; done
	bpftrace -e "$(cat $D/age.bt) interval:s:8 { exit(); }" > $O/age.txt 2>&1
) &
WARM=5 RUNTIME=20 ./write-check.sh $n; rc=$?
wait
grep -E '^@[a-z_]+: (count|avg)|^@[a-z_]+: count' $O/age.txt
say "age-w done"
exit $rc
