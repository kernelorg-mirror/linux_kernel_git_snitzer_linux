#!/bin/bash
# ack-w.sh <n>: FLAMEGRAPH round 197, step 1.  One write-check.sh pass
# on EF5C at common.sh's setting (256 KiB WRITEs, window 20), WARM=5
# RUNTIME=20, and from the run's sixth second 8 s of ack.bt into
# ack.txt, the WRITEs counted over the same 8 s into ack-window.txt.
# The probes cost the run some rate: the pass's GB/s is not a check.
set -u
D=$(cd "$(dirname "$0")" && pwd)
X=/home/serviceadmin/snitm/kernel/linux/NFSD_TCP_WRITE_ZEROCOPY/xeu-rig; cd "$X" || exit 1
. ./common.sh > /dev/null 2>&1
n=${1:?ack-w.sh <n>}; O=$L/t2-r$n
say() { echo "$(date +%T) $*"; }
[ -e $O ] && { say "t2-r$n exists"; exit 1; }
[ "$(cat /sys/module/sunrpc/srcversion)" = EF5C4F276ACB7ADF5A4CCA3 ] || { say "sunrpc is not EF5C"; exit 1; }
mkdir -p $O
writes() { awk '/^proc3 /{print $10}' /proc/net/rpc/nfsd; }
(
	W=$O/run/wire-sec.tsv
	for i in $(seq 1500); do [ -f $W ] && [ $(wc -l < $W) -ge 6 ] && break; sleep 0.2; done
	w0=$(writes)
	bpftrace -e "$(cat $D/ack.bt) interval:s:8 { exit(); }" > $O/ack.txt 2>&1
	echo "writes $(( $(writes) - w0 )) (from the probes' start to their end, attach included)" > $O/ack-window.txt
) &
WARM=5 RUNTIME=20 ./write-check.sh $n; rc=$?
wait
cat $O/ack-window.txt
grep -E '^@(calls|ack_read|ack_other|clamp|rcv_wnd|mss)' $O/ack.txt
say "ack-w done"
exit $rc
