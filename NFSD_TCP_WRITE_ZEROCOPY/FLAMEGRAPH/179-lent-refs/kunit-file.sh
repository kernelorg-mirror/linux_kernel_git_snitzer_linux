#!/bin/bash
# kunit-file.sh: FLAMEGRAPH round 179, nfsd 3B32's linked suites: the
# export borrow suite (sunrpc-nfsd-export-borrow, c8e3694f4ce2e's cases)
# and the rtc READ suite (sunrpc-nfsd-rtc, 7ceb4978df57f's three lent
# cases), one nfsd load each, as round 175's kunit-all.sh runs them: the
# nfs units stopped, nfsd and kunit unloaded, kunit loaded enable=1,
# nfsd loaded from updates/ with filter_glob naming each suite in turn,
# its results copied from debugfs; then nfsd and kunit unloaded and the
# stack in updates/ put back (swap-sunrpc.sh STACK=), settled.sh apply.
# Every step through step.sh.
set -u
X=/home/serviceadmin/snitm/kernel/linux/NFSD_TCP_WRITE_ZEROCOPY/xeu-rig; cd "$X" || exit 1
. ./common.sh > /dev/null 2>&1
LD=/var/tmp/zc-run-logs/kunit-file-179; mkdir -p $LD
U=/lib/modules/$(uname -r)/updates
S=$LD/stack
FG=/sys/module/kunit/parameters/filter_glob
UNITS="nfs-server nfs-mountd nfs-idmapd nfsdcld rpc-statd rpc-gssd gssproxy"
NONE=zc-no-suite
st() { ./step.sh $LD "$@"; }
say() { echo "$(date +%T) $*"; }
filt() { printf %s "$1" > $FG; }
[ "$(modinfo -F srcversion $U/nfsd.ko)" = 3B322B07C681FF4DDC51542 ] || { say "updates/'s nfsd is not 3B32"; exit 1; }
[ "$(ss -Htn state established '( sport = :2049 )' | wc -l)" = 0 ] || { say "a client is connected"; exit 1; }
[ "$(cat /sys/kernel/kexec_crash_loaded)" = 1 ] || { say "kdump not armed"; exit 1; }
rm -rf $S; mkdir -p $S; cp $U/sunrpc.ko $U/nfsd.ko $S/; sync
say "running: sunrpc $(cat /sys/module/sunrpc/srcversion), nfsd $(cat /sys/module/nfsd/srcversion)"
restore() {
	filt $NONE 2>/dev/null
	lsmod | grep -q '^nfsd ' && st restore-rmmod-nfsd rmmod nfsd
	st restore-kunit-off modprobe -r kunit
	st restore env STACK=$S SUNRPC_KO=none ./swap-sunrpc.sh
	st settled ./settled.sh apply
}
st stop-units systemctl stop $UNITS
st umount-nfsd umount /proc/fs/nfsd
st rmmod-nfsd rmmod nfsd || { say "nfsd will not unload"; restore; exit 1; }
st rmmod-kunit modprobe -r kunit || { say "kunit will not unload"; restore; exit 1; }
st kunit-on modprobe kunit enable=1 filter_glob=$NONE
for G in sunrpc-nfsd-export-borrow sunrpc-nfsd-rtc; do
	lsmod | grep -q '^nfsd ' && st rmmod-nfsd-$G rmmod nfsd
	filt $G
	st load-nfsd-$G modprobe nfsd
	cp /sys/kernel/debug/kunit/$G/results $LD/results.$G 2>/dev/null
	dmesg > $LD/dmesg.$G
	filt $NONE
	say "suite $G: $(grep -E '^# Totals' $LD/results.$G | tail -1)"
	grep -E '^\s*not ok ' $LD/results.$G | sed 's/^/  /'
done
restore
n=$(grep -cE 'WARNING:|BUG:|Oops' <(dmesg | sed -n "/zc-step stop-units: start/,\$p"))
say "kernel warnings since the first step: $n"
say "after: sunrpc $(cat /sys/module/sunrpc/srcversion), nfsd $(cat /sys/module/nfsd/srcversion); $(./settled.sh audit rest 2>&1 | tail -1)"
say "kunit-file done"
