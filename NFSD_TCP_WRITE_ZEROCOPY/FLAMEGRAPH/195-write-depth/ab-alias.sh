#!/bin/bash
# ab-alias.sh: FLAMEGRAPH round 195, the window's head-of-line wait taken
# off the other drives (Mike, 24 November: "run the SRV_ALIAS A/B, then
# the receipt-time window").  WRITE passes framed (wframe.sh) in turns:
# t2-r1632 S (the settled setting: a port's four mounts share its 16
# connections), r1633 A (SRV_ALIAS=1: each drive mounted from its own
# server address, 16 connections of its own), r1634 S, r1635 A.  The
# receive budget's stats before and after each run (admissions, window
# refusals), and the region's pages in use as twoport samples them.  A
# measure only: a server address a drive is not a general setting.
set -u
D=$(cd "$(dirname "$0")" && pwd)
L=/var/tmp/zc-run-logs; S=/sys/module/sunrpc/parameters/svc_tcp_rx_budget_stats
say() { echo "$(date +%T) $*"; }
for n in 1632 1633 1634 1635; do [ -e $L/t2-r$n ] && { say "t2-r$n exists"; exit 1; }; done
for r in 1632:S 1633:A 1634:S 1635:A; do
	n=${r%:*} s=${r#*:}
	a=$(cat $S)
	if [ $s = A ]; then SRV_ALIAS=1 $D/wframe.sh $n > $L/ab-alias-195-$n.out 2>&1; else $D/wframe.sh $n > $L/ab-alias-195-$n.out 2>&1; fi
	b=$(cat $S)
	d=$(printf '%s\n%s\n' "$a" "$b" | awk 'NR == 1 {for (i = 1; i < NF; i += 2) v[$i] = $(i + 1); next} {for (i = 1; i < NF; i += 2) if ($i == "admitted" || $i == "target_paused" || $i == "copies") printf "%s +%d ", $i, $(i + 1) - v[$i]}')
	say "t2-r$n $s: $(grep -E 'write check' $L/ab-alias-195-$n.out | sed 's/.*write check: //')"
	say "t2-r$n $s: $(cat $L/t2-r$n/frame.txt 2>/dev/null | cut -d'|' -f2-)"
	say "t2-r$n $s: $d| $(grep -m1 'region pages in use, sampled' $L/t2-r$n/run/summary.txt | sed 's/.*lower bound of the peak): /region in use: /') | connections $(grep -c . $L/t2-r$n/srv-ss.txt 2>/dev/null | awk '{print int($1 / 20)}') a sample"
done
say "ab-alias done"
