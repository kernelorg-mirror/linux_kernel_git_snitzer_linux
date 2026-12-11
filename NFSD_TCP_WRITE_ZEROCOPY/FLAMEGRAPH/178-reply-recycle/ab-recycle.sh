#!/bin/bash
# ab-recycle.sh: FLAMEGRAPH round 178, the reply page recycle for small
# replies (Mike, 23 November: "yes, bring back the recycle for small
# replies").  t2-r1482's sunrpc stage gave 0.34 us a READ to the reply
# pages' turnover (svc_fill_pages 0.27, the release 0.07): each READ's
# head and data pages leave with their skbs, the ACK frees them on a
# ring CPU, and the nfsd CPU refills from the zone.  The tip's
# svc_reply_recycle (pages each CPU keeps; 0 is off) keeps the released
# pages on the releasing CPU's FIFO and refills from it once TCP has let
# them go, the send unchanged.  sunrpc 4F73 ($L/sunrpc-178-recycle,
# built from the tip; F1BC with the recycle, its exports the same) goes
# in once with nfsd FDC9; then t2-r1483 at 0, r1484 at 1024, r1485 at
# 0, r1486 at 1024, each through round 175's profile-place.sh
# (RTC_SNAP=1, SUNRPC_SV 4F73), the recycle's counters before and after
# each; then the WRITE pass (r1487) and the READ pass (r1488) at 1024.
# Then 0 and F1BC back in updates/.  settled.sh does not hold the
# recycle, so the audit reads the settled setting at either value.
set -u
X=/home/serviceadmin/snitm/kernel/linux/NFSD_TCP_WRITE_ZEROCOPY/xeu-rig; cd "$X" || exit 1
. ./common.sh > /dev/null 2>&1
LD=/var/tmp/zc-run-logs/ab-recycle-178; mkdir -p $LD
U=/lib/modules/$(uname -r)/updates; NSV=FDC929E3275B75DD934AAAC
A=$L/sunrpc-177-rbcount/sunrpc/sunrpc.ko ASV=F1BC30107C68CFF14BCCBAF
B=$L/sunrpc-178-recycle/sunrpc/sunrpc.ko BSV=4F73FD2A0618BECBEA25630
P=/sys/module/sunrpc/parameters
st() { ./step.sh $LD "$@"; }
say() { echo "$(date +%T) $*"; }
for n in 1483 1484 1485 1486 1487 1488; do [ -e $L/t2-r$n ] && { say "t2-r$n exists"; exit 1; }; done
[ "$(cat /sys/kernel/kexec_crash_loaded)" = 1 ] || { say "kdump not armed"; exit 1; }
[ "$(ss -Htn state established '( sport = :2049 )' | wc -l)" = 0 ] || { say "a client is connected"; exit 1; }
[ "$(modinfo -F srcversion $A)" = $ASV ] && [ "$(modinfo -F srcversion $B)" = $BSV ] || { say "the modules are not F1BC and 4F73"; exit 1; }
[ "$(modinfo -F srcversion $U/nfsd.ko)" = $NSV ] || { say "updates/'s nfsd is not $NSV"; exit 1; }
cp $U/nfsd.ko $LD/nfsd.ko; sync
swapto() {	# swapto <A|B>: that sunrpc and nfsd FDC9 into updates/, then the settled setting
	local ko sv
	[ $1 = A ] && { ko=$A; sv=$ASV; } || { ko=$B; sv=$BSV; }
	[ "$(cat /sys/module/sunrpc/srcversion)" = $sv ] && return 0
	rm -rf $LD/stack; mkdir -p $LD/stack; cp $ko $LD/nfsd.ko $LD/stack/; sync
	st install-$sv env STACK=$LD/stack SUNRPC_KO=none ./swap-sunrpc.sh
	st settled-$sv ./settled.sh apply
	./settled.sh audit rest 2>&1 | tail -1 | grep -q 'the settled setting' ||
		{ say "after the swap to $sv: $(./settled.sh audit rest 2>&1 | tail -1)"; return 1; }
	[ "$(cat /sys/module/sunrpc/srcversion)" = $sv ] && [ "$(cat /sys/module/nfsd/srcversion)" = $NSV ] ||
		{ say "running sunrpc $(cat /sys/module/sunrpc/srcversion), nfsd $(cat /sys/module/nfsd/srcversion)"; return 1; }
	say "running sunrpc $sv, nfsd $NSV; $(./settled.sh audit rest 2>&1 | tail -1)"
}
recycle() {	# recycle <pages>
	st recycle-$1 sh -c "echo $1 > $P/svc_reply_recycle"
	[ "$(cat $P/svc_reply_recycle)" = $1 ] || { say "svc_reply_recycle reads $(cat $P/svc_reply_recycle), not $1"; return 1; }
}
swapto B || exit 1
for r in 1483:0 1484:1024 1485:0 1486:1024; do
	n=${r%%:*} v=${r##*:}
	recycle $v || exit 1
	say "t2-r$n: sunrpc $BSV, svc_reply_recycle $v; before: $(cat $P/svc_reply_recycle_stats)"
	RTC_SNAP=1 SUNRPC_SV=$BSV ../FLAMEGRAPH/175-xfs-ilock/profile-place.sh $n 1
	say "t2-r$n after: $(cat $P/svc_reply_recycle_stats)"
done
recycle 1024 || exit 1
say "t2-r1487: WRITE pass, svc_reply_recycle 1024; before: $(cat $P/svc_reply_recycle_stats)"
./write-check.sh 1487
say "t2-r1487 after: $(cat $P/svc_reply_recycle_stats)"
say "t2-r1488: READ pass, svc_reply_recycle 1024; before: $(cat $P/svc_reply_recycle_stats)"
./read-check.sh 1488
say "t2-r1488 after: $(cat $P/svc_reply_recycle_stats)"
recycle 0 || exit 1
say "at 0: $(cat $P/svc_reply_recycle_stats)"
swapto A || exit 1
say "after: sunrpc $(cat /sys/module/sunrpc/srcversion), nfsd $(cat /sys/module/nfsd/srcversion); $(./settled.sh audit rest 2>&1 | tail -1)"
say "ab-recycle all done"
