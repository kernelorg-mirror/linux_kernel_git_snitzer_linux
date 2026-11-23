#!/bin/bash
# profile-aac8-f1bc.sh: FLAMEGRAPH round 177, sunrpc AAC8 against F1BC
# on one boot (Mike, 23 November: "run the AAC8 vs F1BC A/B on this
# boot").  AAC8's 11.37-11.85 us of nfsd CPU a READ came on the boot
# before the crash of 22 November; on this boot F1BC and 0EA5 read
# 11.77-12.19, and nothing AE79 or the tip adds runs on a READ but a
# rough compare ("What AE79 changed against AAC8").  So both on this
# boot: t2-r1477 AAC8, r1478 F1BC, r1479 AAC8, r1480 F1BC, each through
# round 175's profile-place.sh (RTC_SNAP=1, SUNRPC_SV the running side).
# AAC8 is round 176's ab-parked-176/stack-A/sunrpc.ko (the same file as
# updates-546-before-parked-fix/), which ran beside nfsd FDC9 in rounds
# 175 to 177.  Each swap is one step.sh step with nfsd FDC9 beside it,
# then settled.sh apply; F1BC goes back in updates/ at the end.  AAC8
# has no drain counters, so its runs have no per-connection lines;
# placement is from the "placed" line.
set -u
X=/home/serviceadmin/snitm/kernel/linux/NFSD_TCP_WRITE_ZEROCOPY/xeu-rig; cd "$X" || exit 1
. ./common.sh > /dev/null 2>&1
LD=/var/tmp/zc-run-logs/profile-aac8-f1bc-177; mkdir -p $LD
U=/lib/modules/$(uname -r)/updates; NSV=FDC929E3275B75DD934AAAC
A=$L/sunrpc-177-rbcount/sunrpc/sunrpc.ko ASV=F1BC30107C68CFF14BCCBAF
B=$L/ab-parked-176/stack-A/sunrpc.ko BSV=AAC8D247BDF5AB573764F3A
st() { ./step.sh $LD "$@"; }
say() { echo "$(date +%T) $*"; }
for n in 1477 1478 1479 1480; do [ -e $L/t2-r$n ] && { say "t2-r$n exists"; exit 1; }; done
[ "$(cat /sys/kernel/kexec_crash_loaded)" = 1 ] || { say "kdump not armed"; exit 1; }
[ "$(ss -Htn state established '( sport = :2049 )' | wc -l)" = 0 ] || { say "a client is connected"; exit 1; }
[ "$(modinfo -F srcversion $A)" = $ASV ] && [ "$(modinfo -F srcversion $B)" = $BSV ] || { say "the modules are not F1BC and AAC8"; exit 1; }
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
for r in 1477:B 1478:A 1479:B 1480:A; do
	n=${r%%:*} s=${r##*:}
	swapto $s || exit 1
	sv=$(cat /sys/module/sunrpc/srcversion)
	say "t2-r$n: sunrpc $sv"
	RTC_SNAP=1 SUNRPC_SV=$sv ../FLAMEGRAPH/175-xfs-ilock/profile-place.sh $n 1
done
swapto A || exit 1
say "after: sunrpc $(cat /sys/module/sunrpc/srcversion), nfsd $(cat /sys/module/nfsd/srcversion); $(./settled.sh audit rest 2>&1 | tail -1)"
say "profile-aac8-f1bc all done"
