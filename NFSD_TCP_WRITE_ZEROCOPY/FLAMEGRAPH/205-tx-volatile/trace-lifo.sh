#!/bin/bash
# trace-lifo.sh <n>: FLAMEGRAPH round 205, after step 4 (Mike, 27
# November: "yes, run the trace after the A/B").  One framed READ pass
# (round 186's frame.sh) at svc_reply_tx_volatile Y, with lifo-age.bt
# from the load's 28th second for 5 s, as stage0.sh times txack.bt:
# where a sent reply page's time goes between the device's completion
# and its reuse.  Y is set through step.sh before the mount, N again
# after and on any exit.
set -u
X=/home/serviceadmin/snitm/kernel/linux/NFSD_TCP_WRITE_ZEROCOPY/xeu-rig; cd "$X" || exit 1
. ./common.sh > /dev/null 2>&1
H=$(cd ../FLAMEGRAPH/205-tx-volatile && pwd)
P=/sys/module/sunrpc/parameters
say() { echo "$(date +%T) $*"; }
n=${1:?trace-lifo.sh <n>}; O=$L/t2-r$n
[ -e $O ] && { say "t2-r$n exists"; exit 1; }
[ "$(cat /sys/kernel/kexec_crash_loaded)" = 1 ] || { say "kdump not armed"; exit 1; }
[ "$(ss -Htn state established '( sport = :2049 )' | wc -l)" = 0 ] || { say "a client is connected"; exit 1; }
[ "$(cat /sys/module/sunrpc/srcversion)" = 85CEBC69F9D9B2FC91634A0 ] || { say "sunrpc is not 85CE"; exit 1; }
./settled.sh audit rest 2>&1 | tail -1 | grep -q 'the settled setting' || { say "not settled"; exit 1; }
trap 'echo N > $P/svc_reply_tx_volatile; ./settled.sh apply > /dev/null 2>&1; say "on exit: svc_reply_tx_volatile $(cat $P/svc_reply_tx_volatile), $(./settled.sh audit rest 2>&1 | tail -1)"' EXIT
mkdir -p $L/trace-lifo-205
./step.sh $L/trace-lifo-205 vol-$n-Y sh -c "echo Y > $P/svc_reply_tx_volatile" || exit 1
say "t2-r$n: READ pass at Y, lifo-age.bt from the 28th second"
(
	W=$O/run/wire-sec.tsv
	for i in $(seq 6000); do [ -f $W ] && [ $(wc -l < $W) -ge 28 ] && break; sleep 0.2; done
	ss -Htn state established '( sport = :2049 )' | wc -l > $O/socks.txt
	bpftrace -e "$(cat $H/lifo-age.bt) interval:s:5 { exit(); }" > $O/lifo-age.txt 2>&1
) &
../FLAMEGRAPH/186-read-pass-profile/frame.sh $n > $O.frame.out 2>&1
wait
grep 'check:' $O.frame.out | sed "s/.*check: /$(date +%T) t2-r$n check: /"
say "$(cat $O/frame.txt)"
say "t2-r$n: $(cat $P/svc_reply_tx_volatile_stats)"
grep -E '^@(done_to_move|lifo_age)_(sum|n)|^@una_first' $O/lifo-age.txt
awk '/^@done_to_move_sum:/ {s = $2} /^@done_to_move_n:/ {c = $2} /^@lifo_age_sum:/ {ls = $2} /^@lifo_age_n:/ {lc = $2}
	END {if (c) printf "completion to move: %.1f us mean over %d tags\n", s / c, c; if (lc) printf "in the LIFO: %.1f us mean over %d pages\n", ls / lc, lc}' $O/lifo-age.txt
say "trace-lifo done"
