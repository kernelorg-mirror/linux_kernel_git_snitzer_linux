#!/bin/bash
# catch-ring.sh [first] [count]: WRITE passes at the settled setting with
# twoport.sh's NAPI poll probe (NAPI=1), one after another, until a ring
# drops more than 5,000 frames at its tail in the window (the slow state
# of t2-r1652, r1664 and r1673, one ring dropping for the whole pass), or
# count passes.  Each pass's result and per-ring lines are printed as it
# ends.  FLAMEGRAPH round 195, step 10.
cd "$(dirname "$0")/../../xeu-rig" || exit 1
n=${1:-1678}; last=$(( n + ${2:-8} - 1 ))
for ((; n <= last; n++)); do
	NAPI=1 ./write-check.sh $n
	S=/var/tmp/zc-run-logs/t2-r$n/run/summary.txt
	grep -h "^rings of" $S | tr ';' '\n'
	if grep -h "^rings of" $S | grep -oE 'drops tail [0-9]+' | awk '$3 > 5000 {f = 1} END {exit !f}'; then
		echo "caught: t2-r$n"; break
	fi
done
echo "catch-ring done at t2-r$n"
