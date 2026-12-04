#!/bin/bash
# kunit225.sh: FLAMEGRAPH round 225 (Mike, 30 November: "yes, run
# svc_rtc_kunit after the A/B passes").  Waits for ab225.sh's "all done",
# then builds the suite from build 553's sunrpc source with c36fb6f294654
# and 9cdf2f65acbce (the pool tests sized to the new floor) into $K,
# checks its sunrpc.ko is ab225's B (7C99, the same source), puts that
# sunrpc in place, and runs sunrpc_svc_rtc alone, as round 175's
# kunit-all.sh ran it: kunit reloaded enable=1 with a filter matching
# no suite, nfsd unloaded, the suite insmodded with filter '*', its
# results kept from debugfs, then the kernel's own sunrpc and services
# back and settled.sh apply.  Every risky step through step.sh.
set -u
X=/home/serviceadmin/snitm/kernel/linux/NFSD_TCP_WRITE_ZEROCOPY/xeu-rig; cd "$X" || exit 1
. ./common.sh > /dev/null 2>&1
say() { echo "$(date +%T) $*"; }
until grep -q 'ab225 all done' /var/tmp/zc-run-logs/ab225.out; do sleep 20; done
say "ab225 done"
LD=/var/tmp/zc-run-logs/kunit-225; mkdir -p $LD/results
SRC=/var/tmp/zc-run-logs/src-225 K=/var/tmp/zc-run-logs/sunrpc-225-k
U=/lib/modules/$(uname -r)/updates
FG=/sys/module/kunit/parameters/filter_glob NONE=zc-no-suite
UNITS="nfs-server nfs-mountd nfs-idmapd nfsdcld rpc-statd rpc-gssd gssproxy"
st() { ./step.sh $LD "$@"; }
filt() { printf %s "$1" > $FG; }

git -C $X show 9cdf2f65acbce:net/sunrpc/svc_rtc_kunit.c > $SRC/net/sunrpc/svc_rtc_kunit.c
(cd $SRC/NFSD_TCP_WRITE_ZEROCOPY/xeu-rig && ./build-sunrpc.sh $K) > $LD/build.log 2>&1
grep -E ' (warning|error):' $LD/build.log && { say "the build warns or fails: $LD/build.log"; exit 1; }
KO=$K/sunrpc/sunrpc.ko T=$K/sunrpc/svc_rtc_kunit.ko
[ -e $T ] || { say "no $T"; exit 1; }
[ "$(modinfo -F srcversion $KO)" = 7C993AE8AB6C048CA7827C0 ] || { say "sunrpc $(modinfo -F srcversion $KO), not 7C99"; exit 1; }
[ "$(ss -Htn state established '( sport = :2049 )' | wc -l)" = 0 ] || { say "a client is connected"; exit 1; }
[ "$(cat /sys/kernel/kexec_crash_loaded)" = 1 ] || { say "kdump not armed"; exit 1; }
df -h / | tail -1

st swap-in env SUNRPC_KO=$KO ./swap-sunrpc.sh
[ "$(cat /sys/module/sunrpc/srcversion)" = 7C993AE8AB6C048CA7827C0 ] || { say "7C99 did not load"; exit 1; }
was=$(for u in $UNITS; do systemctl is-active -q $u && echo $u; done | paste -sd ' ')
say "running sunrpc $(cat /sys/module/sunrpc/srcversion); active: $was"
sync

restore() {
	filt $NONE 2>/dev/null
	st restore-kunit-off modprobe -r kunit
	rm -f $U/sunrpc.ko; depmod -a
	st restore-swap env SUNRPC_KO=none ./swap-sunrpc.sh
	for u in gssproxy rpc-statd nfsdcld nfs-idmapd nfs-mountd nfs-server; do
		case " $was " in *" $u "*) systemctl is-active -q $u || systemctl start $u ;; esac
	done
	st settled ./settled.sh apply
}
st stop-units systemctl stop $UNITS
st umount-nfsd umount /proc/fs/nfsd
st rmmod-nfsd rmmod nfsd || { say "nfsd will not unload"; restore; exit 1; }
st rmmod-kunit modprobe -r kunit || { say "kunit will not unload"; restore; exit 1; }
st kunit-on modprobe kunit enable=1 filter_glob=$NONE
filt '*'
st load-svcrtc insmod $T
for d in /sys/kernel/debug/kunit/*/; do
	[ -f $d/results ] && cp $d/results $LD/results/$(basename $d)
done
dmesg > $LD/dmesg.svcrtc
filt $NONE
st unload-svcrtc rmmod svc_rtc_kunit
for f in $LD/results/*; do
	say "${f##*/}: $(grep -E '^# Totals' $f | tail -1)"
	grep -E '^\s*not ok ' $f | sed 's/^/    /'
done
restore
n=$(grep -cE 'WARNING:|BUG:|Oops' <(dmesg | sed -n "/zc-step stop-units: start/,\$p"))
say "kernel warnings since the first step: $n"
say "kunit225 done: sunrpc $(cat /sys/module/sunrpc/srcversion), nfsd $(cat /sys/module/nfsd/srcversion 2>/dev/null), $(tail -1 $LD/settled.out)"
