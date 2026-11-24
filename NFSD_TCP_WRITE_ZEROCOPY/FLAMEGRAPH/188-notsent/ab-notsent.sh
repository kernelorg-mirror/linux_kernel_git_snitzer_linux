#!/bin/bash
# ab-notsent.sh: FLAMEGRAPH round 188, the send bound counting only a
# connection's bytes not yet transmitted (Mike, 24 November: "start
# round 188 with option 1").  G is round 184's stackF with sunrpc 02A5
# (b385fe4f25451 on EF5C's source: svc_rtc_held() counts the socket's
# unsent bytes and those below TCP, not its whole send queue), its
# exports EF5C's; F is stackF (EF5C).  First G into updates/ and the
# svc_rtc suite on it: the A/B runs only on 47 of 47 with no kernel
# warning but xsl_emi's.  Then READ passes in turns, t2-r1620 G, r1621
# F, r1622 G, r1623 F, each round 186's frame.sh (read-check.sh with the
# mesh's memory and cache fills, the sockets' queues and every drive's
# reads in flight); a G pass under 77.6 GB/s (the READ mark) stops it.
# F is put back after and stays until Mike decides.
set -u
X=/home/serviceadmin/snitm/kernel/linux/NFSD_TCP_WRITE_ZEROCOPY/xeu-rig; cd "$X" || exit 1
. ./common.sh > /dev/null 2>&1
LD=/var/tmp/zc-run-logs/ab-notsent-188; mkdir -p $LD
NSV=3B322B07C681FF4DDC51542
F=/var/tmp/zc-run-logs/sunrpc-184-bvec/stackF FSV=EF5C4F276ACB7ADF5A4CCA3
G=/var/tmp/zc-run-logs/sunrpc-188-notsent/stack GSV=02A5268205EB0B111D68FFE
st() { ./step.sh $LD "$@"; }
say() { echo "$(date +%T) $*"; }
for n in 1620 1621 1622 1623; do [ -e $L/t2-r$n ] && { say "t2-r$n exists"; exit 1; }; done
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
K=/var/tmp/zc-run-logs/kunit-svcrtc-188-02a5.out
LD=/var/tmp/zc-run-logs/kunit-svcrtc-188-02a5 SR=/var/tmp/zc-run-logs/sunrpc-188-notsent/sunrpc BSV=$GSV \
	../FLAMEGRAPH/184-recv-again/kunit-svcrtc.sh > $K 2>&1
say "suite: $(grep -E '^# sunrpc_svc_rtc:|^not ok [0-9]+ rtc|kernel warnings since' $K | tr '\n' ' ')"
grep -q '^# sunrpc_svc_rtc: pass:47 fail:0 skip:0 total:47' $K || { say "the suite did not pass 47 of 47: no A/B"; swapto F; exit 1; }
nw=$(sed -n 's/.*kernel warnings since the first step: //p' $K)
ne=$(grep -c 'xemi_tx_poll.*exceeded budget in poll' $K)
[ "${nw:-1}" = "$ne" ] || { say "the suite left $nw kernel warnings, $ne of them xsl_emi's: no A/B"; swapto F; exit 1; }
for r in 1620:G 1621:F 1622:G 1623:F; do
	n=${r%%:*} s=${r##*:}
	swapto $s || exit 1
	say "t2-r$n: $s, sunrpc $(cat /sys/module/sunrpc/srcversion)"
	../FLAMEGRAPH/186-read-pass-profile/frame.sh $n | grep -E 'read check|^t2-r'
	say "t2-r$n $s $(grep -E '^drives of|^server CPUs busy' $L/t2-r$n/run/summary.txt 2>/dev/null | tr '\n' ' ')"
	g=$(grep -m1 '^total' $L/t2-r$n/run.log | grep -oE '[0-9]+\.[0-9]+')
	[ $s = G ] && awk -v g="${g:-0}" 'BEGIN {exit !(g < 77.6)}' && { say "t2-r$n: G read $g GB/s, under the mark: stopped"; break; }
done
swapto F || exit 1
say "after: sunrpc $(cat /sys/module/sunrpc/srcversion), nfsd $(cat /sys/module/nfsd/srcversion); $(./settled.sh audit rest 2>&1 | tail -1)"
say "ab-notsent all done"
