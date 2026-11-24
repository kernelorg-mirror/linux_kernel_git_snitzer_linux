#!/bin/bash
# kunit-svcrtc.sh: FLAMEGRAPH round 182, svc_rtc_kunit (sunrpc_svc_rtc) on
# the parked count kept on the CPUs' shards (Mike, 24 November: "yes, run
# the KUnit suite first then the A/B").  First the stack in updates/
# (sunrpc 5C3E, nfsd 3B32) is kept in $LD/stackA for the A/B, and
# build-svcstack.sh's stack from 69663cadec80c (sunrpc BEBF,
# $L/svcstack-182-parked/stack) is put in its place with swap-sunrpc.sh;
# then round 175's run of the suite: built with that stack
# ($L/svcstack-182-parked/rpc/sunrpc/svc_rtc_kunit.ko), loaded with insmod
# under kunit enable=1 and filter_glob='*', nfs units stopped and nfsd
# unloaded, sunrpc's rtc settings at their defaults; then nfsd and units
# back and settled.sh apply.  It last ran 46 of 46 (22 November, 01:31).
# The pool cases (rtc_e2e_pool_*) read the parked count the commits move.
# BEBF stays in updates/ for the A/B.  Every step through step.sh; the
# plan for a crash is HANDOFF-kunit-all.md.
set -u
X=/home/serviceadmin/snitm/kernel/linux/NFSD_TCP_WRITE_ZEROCOPY/xeu-rig; cd "$X" || exit 1
. ./common.sh > /dev/null 2>&1
LD=/var/tmp/zc-run-logs/kunit-svcrtc-182; mkdir -p $LD/results
U=/lib/modules/$(uname -r)/updates
B=/var/tmp/zc-run-logs/svcstack-182-parked
SR=$B/rpc/sunrpc
BSV=BEBFD8311197657450651EA ASV=5C3EB57139D50BC5C69EE53 NSV=3B322B07C681FF4DDC51542
NK=$SR/svc_rtc_kunit.ko
FG=/sys/module/kunit/parameters/filter_glob
UNITS="nfs-server nfs-mountd nfs-idmapd nfsdcld rpc-statd rpc-gssd gssproxy"
NONE=zc-no-suite
G=sunrpc_svc_rtc
st() { ./step.sh $LD "$@"; }
say() { echo "$(date +%T) $*"; }
# no newline: filter_glob keeps it, and "*\n" matches no suite
filt() { printf %s "$1" > $FG; }

[ -e $NK ] || { say "no $NK"; exit 1; }
[ "$(modinfo -F srcversion $SR/sunrpc.ko)" = $BSV ] && [ "$(modinfo -F srcversion $B/stack/sunrpc.ko)" = $BSV ] ||
	{ say "the built sunrpc is not $BSV"; exit 1; }
[ "$(ss -Htn state established '( sport = :2049 )' | wc -l)" = 0 ] || { say "a client is connected"; exit 1; }
[ "$(cat /sys/kernel/kexec_crash_loaded)" = 1 ] || { say "kdump not armed"; exit 1; }
if [ "$(cat /sys/module/sunrpc/srcversion)" != $BSV ]; then
	[ "$(cat /sys/module/sunrpc/srcversion)" = $ASV ] && [ "$(modinfo -F srcversion $U/sunrpc.ko)" = $ASV ] &&
		[ "$(modinfo -F srcversion $U/nfsd.ko)" = $NSV ] || { say "running and updates/ are not 5C3E and 3B32"; exit 1; }
	rm -rf $LD/stackA; mkdir -p $LD/stackA; cp $U/sunrpc.ko $U/nfsd.ko $LD/stackA/; sync
	st install-$BSV env STACK=$B/stack SUNRPC_KO=none ./swap-sunrpc.sh
	st settled-$BSV ./settled.sh apply
fi
[ "$(cat /sys/module/sunrpc/srcversion)" = $BSV ] && [ "$(modinfo -F srcversion $U/nfsd.ko)" = $NSV ] ||
	{ say "running sunrpc $(cat /sys/module/sunrpc/srcversion), updates/'s nfsd $(modinfo -F srcversion $U/nfsd.ko)"; exit 1; }
./settled.sh audit rest 2>&1 | tail -1 | grep -q 'the settled setting' ||
	{ say "after the swap: $(./settled.sh audit rest 2>&1 | tail -1)"; exit 1; }
WAS=$(for u in $UNITS; do systemctl is-active -q $u && echo $u; done | paste -sd ' ')
say "units active: ${WAS:-none}"
say "running: sunrpc $(cat /sys/module/sunrpc/srcversion), nfsd $(cat /sys/module/nfsd/srcversion 2>/dev/null), suite $(modinfo -F srcversion $NK), tree $(git -C $X rev-parse --short=13 HEAD)"
sync

restore() {
	lsmod | grep -q '^kunit ' && filt $NONE
	lsmod | grep -q '^svc_rtc_kunit ' && st restore-rmmod-suite rmmod svc_rtc_kunit
	st restore-kunit-off modprobe -r kunit
	st restore-nfsd modprobe nfsd
	st restore-mount systemctl start proc-fs-nfsd.mount
	[ -n "$WAS" ] && st restore-units systemctl start $WAS
	st settled ./settled.sh apply
}
st stop-units systemctl stop $UNITS
st umount-nfsd umount /proc/fs/nfsd
st rmmod-nfsd rmmod nfsd || { say "nfsd will not unload"; restore; exit 1; }
lsmod | grep -q '^kunit ' && { st rmmod-kunit modprobe -r kunit || { say "kunit will not unload"; restore; exit 1; }; }
# The suite assumes sunrpc's defaults: the settled svc_rtc_cpus and
# svc_rtc_balance re-pick a placed connection (case 18), and the send
# bound reads the e2e fixture as an svc_sock (the crash of 01:03, case
# 21; the suite now turns it off itself, 09e7cad64e9c7).  restore()'s
# settled.sh apply puts the settled values back.
P=/sys/module/sunrpc/parameters
for kv in svc_rtc_cpus= svc_rtc_balance=N svc_rtc_spill_cpus= svc_rtc_send_more=N svc_rtc_rebalance_ms=0 svc_rtc_send_max=0; do
	k=${kv%%=*} v=${kv#*=}
	[ -w $P/$k ] && st param-$k sh -c "echo '$v' > $P/$k"
done
st kunit-on modprobe kunit enable=1 filter_glob='*'
st load-$G insmod $NK
for d in /sys/kernel/debug/kunit/*/; do
	[ -f $d/results ] && cp $d/results $LD/results/$(basename $d) 2>/dev/null
done
dmesg > $LD/dmesg.$G
filt $NONE
sed -n "/Subtest: $G/,/ok 1 $G\$/p" $LD/dmesg.$G | grep -E '^\[[^]]*\] +(not ok|# .*: pass:)|^\[[^]]*\] (# |not ok )' | sed 's/^\[[^]]*\] *//'
st unload-$G rmmod svc_rtc_kunit

restore
n=$(grep -cE 'WARNING:|BUG:|Oops' <(dmesg | sed -n "/zc-step stop-units: start/,\$p"))
say "kernel warnings since the first step: $n"
say "kunit-svcrtc-182 done: sunrpc $(cat /sys/module/sunrpc/srcversion), nfsd $(cat /sys/module/nfsd/srcversion)"
