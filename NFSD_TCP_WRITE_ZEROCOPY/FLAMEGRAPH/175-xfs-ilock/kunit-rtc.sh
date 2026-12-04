#!/bin/bash
# kunit-rtc.sh: FLAMEGRAPH round 175, the sunrpc-nfsd-rtc suite again
# (Mike, 22 November: "rerun the rtc suite"), on an nfsd built with
# dd3bc06091a0f, its READ requests given an export: kunit-all.sh's run
# took tardis2 down in its first case on a NULL fh_export.  The nfsd is
# build-nfsd.sh's from the tip (/var/tmp/zc-run-logs/nfsd-175-rtcfix),
# loaded with insmod under kunit enable=1 and the filter naming the
# suite, so the suite runs as it loads; then updates/'s nfsd (FDC9...)
# put back and settled.sh apply.  Every step through step.sh.  The plan
# for a crash is HANDOFF-kunit-all.md, "If the host goes down".
set -u
X=/home/serviceadmin/snitm/kernel/linux/NFSD_TCP_WRITE_ZEROCOPY/xeu-rig; cd "$X" || exit 1
. ./common.sh > /dev/null 2>&1
LD=/var/tmp/zc-run-logs/kunit-rtc-175; mkdir -p $LD/results
U=/lib/modules/$(uname -r)/updates
NK=/var/tmp/zc-run-logs/nfsd-175-rtcfix/nfsd/nfsd.ko
FG=/sys/module/kunit/parameters/filter_glob
UNITS="nfs-server nfs-mountd nfs-idmapd nfsdcld rpc-statd rpc-gssd gssproxy"
NONE=zc-no-suite
G=sunrpc-nfsd-rtc
st() { ./step.sh $LD "$@"; }
say() { echo "$(date +%T) $*"; }
# no newline: filter_glob keeps it, and "*\n" matches no suite
filt() { printf %s "$1" > $FG; }

[ -e $NK ] || { say "no $NK"; exit 1; }
[ "$(modinfo -F srcversion $U/nfsd.ko)" = FDC929E3275B75DD934AAAC ] ||
	{ say "updates/'s nfsd is not FDC929E3275B75DD934AAAC"; exit 1; }
[ "$(ss -Htn state established '( sport = :2049 )' | wc -l)" = 0 ] || { say "a client is connected"; exit 1; }
[ "$(cat /sys/kernel/kexec_crash_loaded)" = 1 ] || { say "kdump not armed"; exit 1; }
WAS=$(for u in $UNITS; do systemctl is-active -q $u && echo $u; done | paste -sd ' ')
say "units active: ${WAS:-none}"
say "running: sunrpc $(cat /sys/module/sunrpc/srcversion), nfsd $(cat /sys/module/nfsd/srcversion 2>/dev/null), test nfsd $(modinfo -F srcversion $NK), tree $(git -C $X rev-parse --short=13 HEAD)"
sync

restore() {
	lsmod | grep -q '^kunit ' && filt $NONE
	lsmod | grep -q '^nfsd ' && st restore-rmmod-nfsd rmmod nfsd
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
st kunit-on modprobe kunit enable=1 filter_glob=$G
st load-$G insmod $NK
for d in /sys/kernel/debug/kunit/*/; do
	[ -f $d/results ] && cp $d/results $LD/results/$(basename $d) 2>/dev/null
done
dmesg > $LD/dmesg.$G
filt $NONE
sed -n "/Subtest: $G/,/ok 1 $G\$/p" $LD/dmesg.$G | grep -E '^\[[^]]*\] +(not ok|# .*: pass:)|^\[[^]]*\] (# |not ok )' | sed 's/^\[[^]]*\] *//'

restore
n=$(grep -cE 'WARNING:|BUG:|Oops' <(dmesg | sed -n "/zc-step stop-units: start/,\$p"))
say "kernel warnings since the first step: $n"
say "kunit-rtc done: sunrpc $(cat /sys/module/sunrpc/srcversion), nfsd $(cat /sys/module/nfsd/srcversion)"
