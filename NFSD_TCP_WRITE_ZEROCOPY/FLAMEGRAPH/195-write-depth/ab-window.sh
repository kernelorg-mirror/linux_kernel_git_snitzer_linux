#!/bin/bash
# ab-window.sh: FLAMEGRAPH round 195, the window counted from a record's
# receipt (Mike, 24 November: "stop the A/B and start the receipt-time
# window").  G is round 184's stackF with sunrpc 6A9D (d134470740d87 on
# EF5C's source: a loaned record takes its place in its target's window
# at its publication, not its first region skb), its exports EF5C's; F
# is stackF (EF5C).  First G into updates/ and the svc_rtc suite on it
# (no case covers the window; the suite is the gate on a new sunrpc):
# the A/B runs only on 47 of 47 with no kernel warning but xsl_emi's.
# Then framed WRITE passes in turns (wframe.sh), t2-r1636 G, r1637 F,
# r1638 G, r1639 F, with the receive budget's admissions and window
# refusals over each and the region's pages in use; a G pass under 77.6
# GB/s (the WRITE mark) stops it.  F is put back after.
set -u
X=/home/serviceadmin/snitm/kernel/linux/NFSD_TCP_WRITE_ZEROCOPY/xeu-rig; cd "$X" || exit 1
. ./common.sh > /dev/null 2>&1
LD=/var/tmp/zc-run-logs/ab-window-195; mkdir -p $LD
NSV=3B322B07C681FF4DDC51542
F=/var/tmp/zc-run-logs/sunrpc-184-bvec/stackF FSV=EF5C4F276ACB7ADF5A4CCA3
G=/var/tmp/zc-run-logs/sunrpc-195-window/stack GSV=6A9D89128BB1D4E7612FBD4
st() { ./step.sh $LD "$@"; }
say() { echo "$(date +%T) $*"; }
for n in 1636 1637 1638 1639; do [ -e $L/t2-r$n ] && { say "t2-r$n exists"; exit 1; }; done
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
swapto G || exit 1
K=/var/tmp/zc-run-logs/kunit-svcrtc-195-6a9d.out
LD=/var/tmp/zc-run-logs/kunit-svcrtc-195-6a9d SR=/var/tmp/zc-run-logs/sunrpc-195-window/sunrpc BSV=$GSV \
	../FLAMEGRAPH/184-recv-again/kunit-svcrtc.sh > $K 2>&1
say "suite: $(grep -E '^# sunrpc_svc_rtc:|^not ok [0-9]+ rtc|kernel warnings since' $K | tr '\n' ' ')"
grep -q '^# sunrpc_svc_rtc: pass:47 fail:0 skip:0 total:47' $K || { say "the suite did not pass 47 of 47: no A/B"; swapto F; exit 1; }
nw=$(sed -n 's/.*kernel warnings since the first step: //p' $K)
ne=$(grep -c 'xemi_tx_poll.*exceeded budget in poll' $K)
[ "${nw:-1}" = "$ne" ] || { say "the suite left $nw kernel warnings, $ne of them xsl_emi's: no A/B"; swapto F; exit 1; }
S=/sys/module/sunrpc/parameters/svc_tcp_rx_budget_stats
for r in 1636:G 1637:F 1638:G 1639:F; do
	n=${r%%:*} s=${r##*:}
	swapto $s || exit 1
	say "t2-r$n: $s, sunrpc $(cat /sys/module/sunrpc/srcversion)"
	a=$(cat $S)
	../FLAMEGRAPH/195-write-depth/wframe.sh $n > $LD/wframe-$n.out 2>&1
	b=$(cat $S)
	d=$(printf '%s\n%s\n' "$a" "$b" | awk 'NR == 1 {for (i = 1; i < NF; i += 2) v[$i] = $(i + 1); next} {for (i = 1; i < NF; i += 2) if ($i == "admitted" || $i == "target_paused" || $i == "copies") printf "%s +%d ", $i, $(i + 1) - v[$i]}')
	say "t2-r$n $s: $(grep -E 'write check' $LD/wframe-$n.out | sed 's/.*write check: //')"
	say "t2-r$n $s: $(cut -d'|' -f2- $L/t2-r$n/frame.txt 2>/dev/null)"
	say "t2-r$n $s: $d| $(grep -m1 'region pages in use, sampled' $L/t2-r$n/run/summary.txt | sed 's/.*lower bound of the peak): /region in use: /')"
	g=$(grep -m1 '^total' $L/t2-r$n/run.log | grep -oE '[0-9]+\.[0-9]+')
	[ $s = G ] && awk -v g="${g:-0}" 'BEGIN {exit !(g < 77.6)}' && { say "t2-r$n: G wrote $g GB/s, under the mark: stopped"; break; }
done
swapto F || exit 1
say "after: sunrpc $(cat /sys/module/sunrpc/srcversion), nfsd $(cat /sys/module/nfsd/srcversion); $(./settled.sh audit rest 2>&1 | tail -1)"
say "ab-window all done"
