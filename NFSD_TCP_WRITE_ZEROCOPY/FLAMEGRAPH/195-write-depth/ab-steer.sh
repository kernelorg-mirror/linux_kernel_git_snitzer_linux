#!/bin/bash
# ab-steer.sh: FLAMEGRAPH round 195, the client's steering (Mike, 25
# November: "are you using XTS and RDS on the client?", "yes, run both
# client steering A/Bs").  The client's mlx5 ports have XPS (tx-i on CPU
# i, mlx5's own map) but no RPS, RFS or aRFS, and irqbalance has put each
# channel's interrupt away from its queue's XPS CPU (1 of 48 and 0 of 48
# on their own).  With twoport.sh's CLI_PREP and CLI_UNPREP around each
# run (/root/zc-steer.sh on the client, restored after every run): B the
# client as it is, L each channel's interrupt on its tx queue's XPS CPU,
# R that and aRFS.  Framed WRITE passes (wframe.sh, DEPTH=1: each drive
# sampled every 2 ms) in turns, t2-r1652 B, r1653 L, r1654 R, r1655 B,
# r1656 L, r1657 R; then READ passes (round 186's frame.sh), t2-r1658 B,
# r1659 L, r1660 R.  EF5C at the settled setting throughout.  RUNS=
# gives other runs: A aRFS alone (irqbalance's placement), X that with
# XPS cleared (Mike: "what about only enabling aRFS (so don't use XPS)?").
set -u
D=$(cd "$(dirname "$0")" && pwd)
X=/home/serviceadmin/snitm/kernel/linux/NFSD_TCP_WRITE_ZEROCOPY/xeu-rig; cd "$X" || exit 1
. ./common.sh > /dev/null 2>&1
say() { echo "$(date +%T) $*"; }
RUNS=${RUNS:-1652:B:w 1653:L:w 1654:R:w 1655:B:w 1656:L:w 1657:R:w 1658:B:r 1659:L:r 1660:R:r}
for n in $(for r in $RUNS; do echo ${r%%:*}; done); do [ -e $L/t2-r$n ] && { say "t2-r$n exists"; exit 1; }; done
[ "$(cat /sys/module/sunrpc/srcversion)" = EF5C4F276ACB7ADF5A4CCA3 ] || { say "sunrpc is not EF5C"; exit 1; }
$SSHC 'test -x /root/zc-steer.sh && test -e /root/zc-steer-saved.txt' || { say "the client has no zc-steer.sh or saved state"; exit 1; }
prep() { case $1 in B) echo "";; L) echo "/root/zc-steer.sh align";; R) echo "/root/zc-steer.sh arfs";; A) echo "/root/zc-steer.sh arfsonly";; X) echo "/root/zc-steer.sh arfsnoxps";; esac; }
for r in $RUNS; do
	n=${r%%:*} s=${r#*:}; k=${s#*:}; s=${s%%:*}
	p=$(prep $s)
	say "t2-r$n: $s ($([ $k = w ] && echo WRITE || echo READ)), client prep: ${p:-none}"
	if [ $k = w ]; then
		CLI_PREP=$p CLI_UNPREP=${p:+/root/zc-steer.sh restore} DEPTH=1 $D/wframe.sh $n > $L/ab-steer-195-$n.out 2>&1
		say "t2-r$n $s: $(grep -E 'write check' $L/ab-steer-195-$n.out | sed 's/.*write check: //')"
		say "t2-r$n $s: $(cut -d'|' -f2- $L/t2-r$n/frame.txt 2>/dev/null)"
		say "t2-r$n $s: drives $(head -1 $L/t2-r$n/depth.txt 2>/dev/null | sed 's/.*all eight: //')"
	else
		CLI_PREP=$p CLI_UNPREP=${p:+/root/zc-steer.sh restore} ../FLAMEGRAPH/186-read-pass-profile/frame.sh $n > $L/ab-steer-195-$n.out 2>&1
		say "t2-r$n $s: $(grep -E 'read check' $L/ab-steer-195-$n.out | sed 's/.*read check: //')"
		say "t2-r$n $s: $(cut -d'|' -f2- $L/t2-r$n/frame.txt 2>/dev/null)"
	fi
	say "t2-r$n $s: client $(grep -E '^client: |client prep' $L/t2-r$n/run/geometry.txt 2>/dev/null | sed 's/.*client prep: //' | tail -1 | cut -c1-120); busy $(grep -m1 -oE 'client [0-9]+% busy|client CPUs? busy[^|]*' $L/t2-r$n/run/summary.txt 2>/dev/null)"
	[ -n "$p" ] && say "t2-r$n $s: $(tail -1 $L/t2-r$n/run/cli-unprep.txt 2>/dev/null)"
done
say "client after: irqbalance $($SSHC 'systemctl is-active irqbalance'), ntuple $($SSHC 'ethtool -k ens3np0 | awk "/^ntuple/ {print \$2}"'), entries $($SSHC 'cat /proc/sys/net/core/rps_sock_flow_entries'); $(./settled.sh audit rest 2>&1 | tail -1)"
say "ab-steer done"
