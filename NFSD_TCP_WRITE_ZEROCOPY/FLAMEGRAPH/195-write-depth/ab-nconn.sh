#!/bin/bash
# ab-nconn.sh: FLAMEGRAPH round 195, more connections a port (Mike, 25
# November: "yes, run the nconnect A/B").  t2-r1672's trace: a port's
# four drives share its 16 connections, and for most of a drive's idle
# time its next WRITE waits behind other drives' records on its
# connection.  This client allows nconnect up to 128 (NFS_MAX_CONNECTIONS
# in this tree).  Framed WRITE passes (wframe.sh, DEPTH=1) in turns:
# t2-r1673 16, r1674 32, r1675 16, r1676 32; then READ passes (round
# 186's frame.sh), t2-r1677 16, r1678 32.  A 32 pass that does not place
# 32 flows a port stops it.  EF5C at the settled setting.
set -u
D=$(cd "$(dirname "$0")" && pwd)
X=/home/serviceadmin/snitm/kernel/linux/NFSD_TCP_WRITE_ZEROCOPY/xeu-rig; cd "$X" || exit 1
. ./common.sh > /dev/null 2>&1
say() { echo "$(date +%T) $*"; }
RUNS=${RUNS:-1673:16:w 1674:32:w 1675:16:w 1676:32:w 1677:16:r 1678:32:r}
for r in $RUNS; do n=${r%%:*}; [ -e $L/t2-r$n ] && { say "t2-r$n exists"; exit 1; }; done
[ "$(cat /sys/module/sunrpc/srcversion)" = EF5C4F276ACB7ADF5A4CCA3 ] || { say "sunrpc is not EF5C"; exit 1; }
for r in $RUNS; do
	n=${r%%:*} s=${r#*:}; k=${s#*:}; c=${s%%:*}
	say "t2-r$n: nconnect $c ($([ $k = w ] && echo WRITE || echo READ))"
	if [ $k = w ]; then
		NCONN=$c DEPTH=1 $D/wframe.sh $n > $L/ab-nconn-195-$n.out 2>&1
		say "t2-r$n $c: $(grep -E 'write check' $L/ab-nconn-195-$n.out | sed 's/.*write check: //')"
		say "t2-r$n $c: drives $(head -1 $L/t2-r$n/depth.txt 2>/dev/null | sed 's/.*all eight: //')"
	else
		NCONN=$c ../FLAMEGRAPH/186-read-pass-profile/frame.sh $n > $L/ab-nconn-195-$n.out 2>&1
		say "t2-r$n $c: $(grep -E 'read check' $L/ab-nconn-195-$n.out | sed 's/.*read check: //')"
	fi
	say "t2-r$n $c: $(cut -d'|' -f2- $L/t2-r$n/frame.txt 2>/dev/null)"
	say "t2-r$n $c: $(grep -E 'placed [0-9]+ flows' $L/t2-r$n/run.log | tr '\n' ' ') | $(grep -m1 -E '^region pages in use, sampled' $L/t2-r$n/run/summary.txt | sed 's/.*peak): //') | $(grep -m1 'client CPUs busy' $L/t2-r$n/run/summary.txt) | $(grep -E '^rings of' $L/t2-r$n/run/summary.txt | grep -oE 'drops tail [0-9]+' | awk '{s += $3} END {print "tail drops", s}')"
	if [ $c != 16 ] && ! grep -q "placed $c flows" $L/t2-r$n/run.log; then say "t2-r$n did not place $c flows a port: stopped"; break; fi
done
say "after: connections $(ss -Htn state established '( sport = :2049 )' | wc -l); $(./settled.sh audit rest 2>&1 | tail -1)"
say "ab-nconn done"
