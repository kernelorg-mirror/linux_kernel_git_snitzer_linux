#!/bin/bash
# ab-hold.sh: FLAMEGRAPH round 195, step 10 (Mike, 25 November: "build
# the record-hold change and run its A/B").  H is the stack built with
# build-svcstack.sh from a9b19fecebeec ("SUNRPC: Hold a record its
# target's window refuses, not its connection", on EF5C's source; a field
# added to struct svc_sock, so 289 exports re-versioned and the eight
# modules swapped whole), sunrpc 6526, nfsd 3B32's source; F is stackF
# (EF5C).  First H into updates/ and the svc_rtc suite on it (no case
# covers the window; the suite is the gate on a new sunrpc): the A/B runs
# only on 47 of 47 with no kernel warning but xsl_emi's.  Then framed
# WRITE passes in turns (wframe.sh, DEPTH=1 for the drives' idle time),
# t2-r1681 H, r1682 F, r1683 H, r1684 F, with the budget's admissions,
# window pauses, records held and their wait over each, and the region's
# pages in use; an H pass under 77.6 GB/s (the WRITE mark) stops it.  If
# both H passes pass, a READ pass on H (t2-r1685).  F is put back after.
set -u
X=/home/serviceadmin/snitm/kernel/linux/NFSD_TCP_WRITE_ZEROCOPY/xeu-rig; cd "$X" || exit 1
. ./common.sh > /dev/null 2>&1
LD=/var/tmp/zc-run-logs/ab-hold-195; mkdir -p $LD
NSV=3B322B07C681FF4DDC51542
F=/var/tmp/zc-run-logs/sunrpc-184-bvec/stackF FSV=EF5C4F276ACB7ADF5A4CCA3
H=/var/tmp/zc-run-logs/svcstack-195-hold/stack HSV=65261B76A4CB25B674026CA
st() { ./step.sh $LD "$@"; }
say() { echo "$(date +%T) $*"; }
for n in 1681 1682 1683 1684 1685; do [ -e $L/t2-r$n ] && { say "t2-r$n exists"; exit 1; }; done
[ "$(cat /sys/kernel/kexec_crash_loaded)" = 1 ] || { say "kdump not armed"; exit 1; }
[ "$(ss -Htn state established '( sport = :2049 )' | wc -l)" = 0 ] || { say "a client is connected"; exit 1; }
for s in F H; do
	eval d=\$$s sv=\$${s}SV
	[ "$(modinfo -F srcversion $d/sunrpc.ko)" = $sv ] && [ "$(modinfo -F srcversion $d/nfsd.ko)" = $NSV ] ||
		{ say "stack $s is not sunrpc $sv"; exit 1; }
done
swapto() {	# swapto <F|H>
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
swapto H || exit 1
K=/var/tmp/zc-run-logs/kunit-svcrtc-195-6526.out
LD=/var/tmp/zc-run-logs/kunit-svcrtc-195-6526 SR=/var/tmp/zc-run-logs/svcstack-195-hold/rpc/sunrpc BSV=$HSV \
	../FLAMEGRAPH/184-recv-again/kunit-svcrtc.sh > $K 2>&1
say "suite: $(grep -E '^# sunrpc_svc_rtc:|^not ok [0-9]+ rtc|kernel warnings since' $K | tr '\n' ' ')"
grep -q '^# sunrpc_svc_rtc: pass:47 fail:0 skip:0 total:47' $K || { say "the suite did not pass 47 of 47: no A/B"; swapto F; exit 1; }
nw=$(sed -n 's/.*kernel warnings since the first step: //p' $K)
ne=$(grep -c 'xemi_tx_poll.*exceeded budget in poll' $K)
[ "${nw:-1}" = "$ne" ] || { say "the suite left $nw kernel warnings, $ne of them xsl_emi's: no A/B"; swapto F; exit 1; }
S=/sys/module/sunrpc/parameters/svc_tcp_rx_budget_stats
hpass=0
for r in 1681:H 1682:F 1683:H 1684:F; do
	n=${r%%:*} s=${r##*:}
	swapto $s || exit 1
	say "t2-r$n: $s, sunrpc $(cat /sys/module/sunrpc/srcversion)"
	a=$(cat $S)
	DEPTH=1 ../FLAMEGRAPH/195-write-depth/wframe.sh $n > $LD/wframe-$n.out 2>&1
	b=$(cat $S)
	d=$(printf '%s\n%s\n' "$a" "$b" | awk 'NR == 1 {for (i = 1; i < NF; i += 2) v[$i] = $(i + 1); next} {for (i = 1; i < NF; i += 2) if ($i == "admitted" || $i == "target_paused" || $i == "target_held" || $i == "target_held_us" || $i == "copies") printf "%s +%d ", $i, $(i + 1) - v[$i]}')
	say "t2-r$n $s: $(grep -E 'write check' $LD/wframe-$n.out | sed 's/.*write check: //')"
	say "t2-r$n $s: $(cut -d'|' -f2- $L/t2-r$n/frame.txt 2>/dev/null)"
	say "t2-r$n $s: $d| $(grep -m1 'region pages in use, sampled' $L/t2-r$n/run/summary.txt | sed 's/.*lower bound of the peak): /region in use: /')"
	say "t2-r$n $s: drives $(sed -n 1p $L/t2-r$n/depth.txt 2>/dev/null)"
	say "t2-r$n $s: $(grep -h '^rings of' $L/t2-r$n/run/summary.txt | grep -oE 'drops tail [0-9]+' | awk '{s += $3; if ($3 > m) m = $3} END {printf "tail drops %d, the most on a ring %d", s, m}')"
	g=$(grep -m1 '^total' $L/t2-r$n/run.log | grep -oE '[0-9]+\.[0-9]+')
	[ $s = H ] && awk -v g="${g:-0}" 'BEGIN {exit !(g >= 77.6)}' && hpass=$((hpass + 1))
	[ $s = H ] && awk -v g="${g:-0}" 'BEGIN {exit !(g < 77.6)}' && { say "t2-r$n: H wrote $g GB/s, under the mark: stopped"; break; }
done
if [ $hpass = 2 ]; then
	swapto H || exit 1
	say "t2-r1685: READ on H"
	./read-check.sh 1685 > $LD/read-1685.out 2>&1
	say "t2-r1685 H: $(grep -E 'read check' $LD/read-1685.out | sed 's/.*read check: //')"
	say "t2-r1685 H: $(cut -d'|' -f2- $L/t2-r1685/frame.txt 2>/dev/null)"
fi
swapto F || exit 1
say "after: sunrpc $(cat /sys/module/sunrpc/srcversion), nfsd $(cat /sys/module/nfsd/srcversion); $(./settled.sh audit rest 2>&1 | tail -1)"
say "ab-hold all done"
