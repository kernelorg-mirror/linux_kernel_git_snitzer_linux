#!/bin/bash
# profile-counters.sh: FLAMEGRAPH round 177, an A/B of the rtc drain
# counters with profile runs (Mike, 22 November: "do the
# counters-reverted A/B with profile runs").  AE79 and the counters
# (B350) took nfsd's CPU a READ from AAC8's 11.37-11.85 us to 12.25-12.46,
# and the count rebalance (F1BC) to 12.00 with the placement even; the
# question is whether the counters cost the rest.  B is the sunrpc built
# from the tip with 8be1170c5b9cd "SUNRPC: Count the rtc drain passes by
# replies sent" and bf7f6b82e238d "SUNRPC: Count the rtc drain passes per
# connection" reverted (net/sunrpc/svc_xprt.c only), in
# $L/sunrpc-177-nocounters, srcversion 0EA5, its exports the same as
# F1BC's; A is F1BC, $L/sunrpc-177-rbcount.  t2-r1473 F1BC, r1474 0EA5,
# r1475 F1BC, r1476 0EA5, each through round 175's profile-place.sh
# (RTC_SNAP=1, SUNRPC_SV the running side; its placement comes from
# rtc_stats' "placed" line, which 0EA5 keeps: the per-connection "conn"
# lines are the counters').  Each swap is one step.sh step with nfsd
# FDC9 beside the sunrpc in the stack, then settled.sh apply; F1BC goes
# back in updates/ at the end.
set -u
X=/home/serviceadmin/snitm/kernel/linux/NFSD_TCP_WRITE_ZEROCOPY/xeu-rig; cd "$X" || exit 1
. ./common.sh > /dev/null 2>&1
LD=/var/tmp/zc-run-logs/profile-counters-177; mkdir -p $LD
U=/lib/modules/$(uname -r)/updates; NSV=FDC929E3275B75DD934AAAC
A=$L/sunrpc-177-rbcount/sunrpc/sunrpc.ko ASV=F1BC30107C68CFF14BCCBAF
B=$L/sunrpc-177-nocounters/sunrpc/sunrpc.ko BSV=0EA5E56FC6D26DEC36B1200
st() { ./step.sh $LD "$@"; }
say() { echo "$(date +%T) $*"; }
for n in 1473 1474 1475 1476; do [ -e $L/t2-r$n ] && { say "t2-r$n exists"; exit 1; }; done
[ "$(cat /sys/kernel/kexec_crash_loaded)" = 1 ] || { say "kdump not armed"; exit 1; }
[ "$(ss -Htn state established '( sport = :2049 )' | wc -l)" = 0 ] || { say "a client is connected"; exit 1; }
[ "$(modinfo -F srcversion $A)" = $ASV ] && [ "$(modinfo -F srcversion $B)" = $BSV ] || { say "the built modules are not F1BC and 0EA5"; exit 1; }
[ "$(modinfo -F srcversion $U/nfsd.ko)" = $NSV ] || { say "updates/'s nfsd is not $NSV"; exit 1; }
cp $U/nfsd.ko $LD/nfsd.ko; sync
swapto() {	# swapto <A|B>: that sunrpc and nfsd FDC9 into updates/, then the settled setting
	local ko sv
	[ $1 = A ] && { ko=$A; sv=$ASV; } || { ko=$B; sv=$BSV; }
	[ "$(cat /sys/module/sunrpc/srcversion)" = $sv ] && return 0
	rm -rf $LD/stack; mkdir -p $LD/stack; cp $ko $LD/nfsd.ko $LD/stack/; sync
	st install-$sv env STACK=$LD/stack SUNRPC_KO=none ./swap-sunrpc.sh
	st settled-$sv ./settled.sh apply
	[ "$(cat /sys/module/sunrpc/srcversion)" = $sv ] && [ "$(cat /sys/module/nfsd/srcversion)" = $NSV ] ||
		{ say "running sunrpc $(cat /sys/module/sunrpc/srcversion), nfsd $(cat /sys/module/nfsd/srcversion)"; return 1; }
	say "running sunrpc $sv, nfsd $NSV; $(./settled.sh audit rest 2>&1 | tail -1)"
}
for r in 1473:A 1474:B 1475:A 1476:B; do
	n=${r%%:*} s=${r##*:}
	swapto $s || exit 1
	sv=$(cat /sys/module/sunrpc/srcversion)
	say "t2-r$n: sunrpc $sv"
	RTC_SNAP=1 SUNRPC_SV=$sv ../FLAMEGRAPH/175-xfs-ilock/profile-place.sh $n 1
done
swapto A || exit 1
say "after: sunrpc $(cat /sys/module/sunrpc/srcversion), nfsd $(cat /sys/module/nfsd/srcversion); $(./settled.sh audit rest 2>&1 | tail -1)"
say "profile-counters all done"
