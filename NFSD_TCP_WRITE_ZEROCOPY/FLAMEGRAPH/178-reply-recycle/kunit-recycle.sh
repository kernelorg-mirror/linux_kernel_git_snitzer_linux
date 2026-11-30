#!/bin/bash
# kunit-recycle.sh: FLAMEGRAPH round 178, the reply page recycle's suite
# (048bd949275ae).  settle-recycle.sh's insmod of it ran nothing: kunit
# is loaded with enable=0 ("kunit: disabled"), and nfsd, which depends
# on it, holds it.  So as round 175's kunit-all.sh does: the nfs units
# stopped, nfsd and kunit unloaded, kunit loaded enable=1 with a filter
# that matches no suite, nfsd loaded again (its own suites do not run),
# then svc_reply_recycle_kunit.ko loaded with filter_glob='*', its
# results copied from debugfs, unloaded; then kunit unloaded and the
# stack in updates/ put back (swap-sunrpc.sh STACK=), settled.sh apply.
# Every step through step.sh.
set -u
X=/home/serviceadmin/snitm/kernel/linux/NFSD_TCP_WRITE_ZEROCOPY/xeu-rig; cd "$X" || exit 1
. ./common.sh > /dev/null 2>&1
LD=/var/tmp/zc-run-logs/kunit-recycle-178; mkdir -p $LD
U=/lib/modules/$(uname -r)/updates
SR=$L/sunrpc-178-scanfix/sunrpc
S=$LD/stack
FG=/sys/module/kunit/parameters/filter_glob
UNITS="nfs-server nfs-mountd nfs-idmapd nfsdcld rpc-statd rpc-gssd gssproxy"
NONE=zc-no-suite
st() { ./step.sh $LD "$@"; }
say() { echo "$(date +%T) $*"; }
filt() { printf %s "$1" > $FG; }
[ "$(modinfo -F srcversion $SR/sunrpc.ko)" = "$(cat /sys/module/sunrpc/srcversion)" ] ||
	{ say "the suite's sunrpc is not the running one"; exit 1; }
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
st nfsd-quiet modprobe nfsd
filt '*'
st load-recycle insmod $SR/svc_reply_recycle_kunit.ko
cp /sys/kernel/debug/kunit/sunrpc_reply_recycle/results $LD/results.txt 2>/dev/null
dmesg > $LD/dmesg.recycle
filt $NONE
st unload-recycle rmmod svc_reply_recycle_kunit
say "suite: $(grep -E '^# Totals' $LD/results.txt | tail -1)"
grep -E '^\s*(not )?ok ' $LD/results.txt | sed 's/^/  /'
restore
n=$(grep -cE 'WARNING:|BUG:|Oops' <(dmesg | sed -n "/zc-step stop-units: start/,\$p"))
say "kernel warnings since the first step: $n"
say "after: sunrpc $(cat /sys/module/sunrpc/srcversion), nfsd $(cat /sys/module/nfsd/srcversion); $(./settled.sh audit rest 2>&1 | tail -1)"
say "kunit-recycle done"
