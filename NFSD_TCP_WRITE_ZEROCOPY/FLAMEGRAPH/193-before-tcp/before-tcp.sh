#!/bin/bash
# before-tcp.sh <n>: FLAMEGRAPH round 193, where a READ waits between the
# drive's completion and its reply's sendmsg (Mike, 24 November: "start
# round 193 tracing the 185 us before TCP").  One READ pass at the
# settled setting on EF5C, round 186's frame.sh (its samples from the
# load's 20th second), and from the 27th second 8 s of before-tcp.bt,
# into $L/t2-r<n>/before-tcp.txt.  BT=age-check.bt traces that instead,
# into age-check.txt.
set -u
BT=${BT:-before-tcp.bt}
D=$(cd "$(dirname "$0")" && pwd)
X=/home/serviceadmin/snitm/kernel/linux/NFSD_TCP_WRITE_ZEROCOPY/xeu-rig; cd "$X" || exit 1
. ./common.sh > /dev/null 2>&1
n=${1:?before-tcp.sh <n>}; O=$L/t2-r$n
say() { echo "$(date +%T) $*"; }
[ -e $O ] && { say "t2-r$n exists"; exit 1; }
[ "$(cat /sys/module/sunrpc/srcversion)" = EF5C4F276ACB7ADF5A4CCA3 ] || { say "sunrpc is not EF5C"; exit 1; }
../FLAMEGRAPH/186-read-pass-profile/frame.sh $n &
pid=$!
W=$O/run/wire-sec.tsv
until { [ -f $W ] && [ $(wc -l < $W) -ge 27 ]; } || ! kill -0 $pid 2>/dev/null; do sleep 0.2; done
if kill -0 $pid 2>/dev/null; then
	say "t2-r$n: tracing 8 s"
	bpftrace -e "$(cat $D/$BT) interval:s:8 { exit(); }" > $O/${BT%.bt}.txt 2>&1
	say "t2-r$n: traced, $(grep mean $O/${BT%.bt}.txt | paste -sd" ")"
fi
wait $pid
say "before-tcp done"
