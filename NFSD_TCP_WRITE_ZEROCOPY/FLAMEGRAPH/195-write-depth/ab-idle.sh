#!/bin/bash
# ab-idle.sh: FLAMEGRAPH round 195, whether the receipt-time window moved
# the WRITE pass's limit (Mike, 25 November: "are you certain that you
# didn't give up on receipt-time window too quickly?", then "yes, run
# both tests").  G is 6A9D's stack (d134470740d87, dropped from the
# branch, kept on kernel-7.3/canary.pre-drop-195), F is stackF (EF5C).
# Framed WRITE passes (wframe.sh; BT=drive-lat.bt, each data drive
# command's latency, and DEPTH=1, each drive's writes in flight every
# 2 ms, both from the load's 5th second for 8 s) in turns: t2-r1646 F, r1647 G at window 10, r1648
# G at window 8 (TARGET_WINDOW=8: about EF5C's pages held), r1649 F,
# r1650 G at 10, r1651 G at 8.  The budget's admissions and window
# refusals over each, the region's pages in use.  6A9D passed the
# svc_rtc suite (47 of 47) on 24 November.  F is put back after.
set -u
X=/home/serviceadmin/snitm/kernel/linux/NFSD_TCP_WRITE_ZEROCOPY/xeu-rig; cd "$X" || exit 1
. ./common.sh > /dev/null 2>&1
LD=/var/tmp/zc-run-logs/ab-idle-195; mkdir -p $LD
NSV=3B322B07C681FF4DDC51542
F=/var/tmp/zc-run-logs/sunrpc-184-bvec/stackF FSV=EF5C4F276ACB7ADF5A4CCA3
G=/var/tmp/zc-run-logs/sunrpc-195-window/stack GSV=6A9D89128BB1D4E7612FBD4
st() { ./step.sh $LD "$@"; }
say() { echo "$(date +%T) $*"; }
for n in 1646 1647 1648 1649 1650 1651; do [ -e $L/t2-r$n ] && { say "t2-r$n exists"; exit 1; }; done
[ "$(cat /sys/kernel/kexec_crash_loaded)" = 1 ] || { say "kdump not armed"; exit 1; }
[ "$(ss -Htn state established '( sport = :2049 )' | wc -l)" = 0 ] || { say "a client is connected"; exit 1; }
for s in F G; do
	eval d=\$$s sv=\$${s}SV
	[ "$(modinfo -F srcversion $d/sunrpc.ko)" = $sv ] && [ "$(modinfo -F srcversion $d/nfsd.ko)" = $NSV ] ||
		{ say "stack $s is not sunrpc $sv"; exit 1; }
done
swapto() {	# swapto <F|G>
	local d sv
	eval d=\$$1 sv=\$${1}SV
	[ "$(cat /sys/module/sunrpc/srcversion)" = $sv ] && return 0
	st install-$sv env STACK=$d SUNRPC_KO=none ./swap-sunrpc.sh
	st settled-$sv ./settled.sh apply
	./settled.sh audit rest 2>&1 | tail -1 | grep -q 'the settled setting' ||
		{ say "after the swap to $sv: $(./settled.sh audit rest 2>&1 | tail -1)"; return 1; }
	[ "$(cat /sys/module/sunrpc/srcversion)" = $sv ] && [ "$(cat /sys/module/nfsd/srcversion)" = $NSV ] ||
		{ say "running sunrpc $(cat /sys/module/sunrpc/srcversion), nfsd $(cat /sys/module/nfsd/srcversion)"; return 1; }
	say "running sunrpc $sv, nfsd $NSV; $(./settled.sh audit rest 2>&1 | tail -1)"
}
S=/sys/module/sunrpc/parameters/svc_tcp_rx_budget_stats
for r in 1646:F:10 1647:G:10 1648:G:8 1649:F:10 1650:G:10 1651:G:8; do
	n=${r%%:*} s=${r#*:}; w=${s#*:}; s=${s%%:*}
	swapto $s || exit 1
	say "t2-r$n: $s, sunrpc $(cat /sys/module/sunrpc/srcversion), window $w"
	a=$(cat $S)
	TARGET_WINDOW=$w BT=drive-lat.bt DEPTH=1 ../FLAMEGRAPH/195-write-depth/wframe.sh $n > $LD/wframe-$n.out 2>&1
	b=$(cat $S)
	d=$(printf '%s\n%s\n' "$a" "$b" | awk 'NR == 1 {for (i = 1; i < NF; i += 2) v[$i] = $(i + 1); next} {for (i = 1; i < NF; i += 2) if ($i == "admitted" || $i == "target_paused" || $i == "copies") printf "%s +%d ", $i, $(i + 1) - v[$i]}')
	say "t2-r$n $s: $(grep -E 'write check' $LD/wframe-$n.out | sed 's/.*write check: //')"
	say "t2-r$n $s: $(cut -d'|' -f2- $L/t2-r$n/frame.txt 2>/dev/null)"
	say "t2-r$n $s: $d| $(grep -m1 'region pages in use, sampled' $L/t2-r$n/run/summary.txt | sed 's/.*lower bound of the peak): /region in use: /')"
	say "t2-r$n $s: drives $(head -1 $L/t2-r$n/depth.txt | sed 's/.*all eight: //'); a command $(grep -m1 '^traced_us' $L/t2-r$n/drive-lat.txt | sed 's/.*mean latency //')"
done
swapto F || exit 1
say "after: sunrpc $(cat /sys/module/sunrpc/srcversion), nfsd $(cat /sys/module/nfsd/srcversion); $(./settled.sh audit rest 2>&1 | tail -1)"
say "ab-idle all done"
