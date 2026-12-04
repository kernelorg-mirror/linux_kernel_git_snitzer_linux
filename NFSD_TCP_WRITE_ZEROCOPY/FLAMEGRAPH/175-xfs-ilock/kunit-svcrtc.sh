#!/bin/bash
# kunit-svcrtc.sh: FLAMEGRAPH round 175, svc_rtc_kunit (sunrpc_svc_rtc)
# on its own (Mike, 22 November: "now run svc_rtc_kunit"), kunit-all.sh's
# step 4, which did not run: the host went down in sunrpc-nfsd-rtc before
# it.  The suite that took tardis2 down on 17 November; its real-service
# teardown's call to address 0 is fixed (c029c67a3f285) and
# rtc_place_task_no_mark updated (97aadad89814a).  Expected to fail, by
# reading: rtc_e2e_pool_serv_ceiling and rtc_e2e_pool_grow_decay (the
# parked count's lag, HANDOFF-kunit-all.md).  The module is
# build-sunrpc.sh's from the tip (/var/tmp/zc-run-logs/sunrpc-parked-fix2,
# its sunrpc the running one), loaded with insmod under kunit enable=1
# and filter_glob='*', with nfs units stopped and nfsd unloaded as in
# kunit-all.sh; then nfsd and units back and settled.sh apply.  Every
# step through step.sh.  The plan for a crash is HANDOFF-kunit-all.md.
set -u
X=/home/serviceadmin/snitm/kernel/linux/NFSD_TCP_WRITE_ZEROCOPY/xeu-rig; cd "$X" || exit 1
. ./common.sh > /dev/null 2>&1
LD=/var/tmp/zc-run-logs/kunit-svcrtc-175; mkdir -p $LD/results
U=/lib/modules/$(uname -r)/updates
SR=/var/tmp/zc-run-logs/sunrpc-parked-fix2/sunrpc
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
[ "$(modinfo -F srcversion $SR/sunrpc.ko)" = "$(cat /sys/module/sunrpc/srcversion)" ] ||
	{ say "the suite's sunrpc is not the running one"; exit 1; }
[ "$(modinfo -F srcversion $U/nfsd.ko)" = FDC929E3275B75DD934AAAC ] ||
	{ say "updates/'s nfsd is not FDC929E3275B75DD934AAAC"; exit 1; }
[ "$(ss -Htn state established '( sport = :2049 )' | wc -l)" = 0 ] || { say "a client is connected"; exit 1; }
[ "$(cat /sys/kernel/kexec_crash_loaded)" = 1 ] || { say "kdump not armed"; exit 1; }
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
say "kunit-rtc done: sunrpc $(cat /sys/module/sunrpc/srcversion), nfsd $(cat /sys/module/nfsd/srcversion)"
