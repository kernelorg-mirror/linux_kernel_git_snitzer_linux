#!/bin/bash
# tx-trace.sh <n>: FLAMEGRAPH round 190, where a READ reply's transmit
# wait goes (Mike, 24 November: "start round 190 with the transmit
# trace").  One READ pass at the settled setting on EF5C, round 186's
# frame.sh (its memory and socket samples from the load's 20th second),
# and from the 27th second 8 s of tx-wait.bt: a reply's wait unsent in
# TCP, its skb's way through IP and the qdisc to xeu_start_xmit(), and
# from there to tcp_wfree() at the transmit completion; TSQ's releases.
# Into $L/t2-r<n>/: frame.txt and the rest, tx-wait.txt.
set -u
D=$(cd "$(dirname "$0")" && pwd)
X=/home/serviceadmin/snitm/kernel/linux/NFSD_TCP_WRITE_ZEROCOPY/xeu-rig; cd "$X" || exit 1
. ./common.sh > /dev/null 2>&1
n=${1:?tx-trace.sh <n>}; O=$L/t2-r$n
say() { echo "$(date +%T) $*"; }
[ -e $O ] && { say "t2-r$n exists"; exit 1; }
[ "$(cat /sys/module/sunrpc/srcversion)" = EF5C4F276ACB7ADF5A4CCA3 ] || { say "sunrpc is not EF5C"; exit 1; }
../FLAMEGRAPH/186-read-pass-profile/frame.sh $n &
pid=$!
W=$O/run/wire-sec.tsv
until { [ -f $W ] && [ $(wc -l < $W) -ge 27 ]; } || ! kill -0 $pid 2>/dev/null; do sleep 0.2; done
if kill -0 $pid 2>/dev/null; then
	say "t2-r$n: tracing 8 s"
	bpftrace -e "$(cat $D/tx-wait.bt) interval:s:8 { exit(); }" > $O/tx-wait.txt 2>&1
	say "t2-r$n: traced, $(grep 'mean us' $O/tx-wait.txt)"
fi
wait $pid
say "tx-trace done"
