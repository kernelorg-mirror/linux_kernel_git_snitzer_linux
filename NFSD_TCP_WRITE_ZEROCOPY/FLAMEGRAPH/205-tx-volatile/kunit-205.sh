#!/bin/bash
# kunit-205.sh: FLAMEGRAPH round 205, stage 1 step 2, the reply page
# recycle's suite (sunrpc_reply_recycle, 14 cases with 2cdc27dfa5e02's
# five) on build 552, whose own sunrpc carries the change; updates/ is
# empty, so the suite is the kernel's own, in internal/.  As round 178's
# kunit-recycle.sh: the nfs units stopped, nfsd and kunit unloaded, kunit
# loaded enable=1 with a filter that matches no suite, nfsd loaded again
# (its own suites do not run), the suite loaded with filter_glob='*', its
# results copied from debugfs, unloaded; then kunit unloaded, nfsd loaded
# again and settled.sh apply.  Every step through step.sh.
set -u
X=/home/serviceadmin/snitm/kernel/linux/NFSD_TCP_WRITE_ZEROCOPY/xeu-rig; cd "$X" || exit 1
. ./common.sh > /dev/null 2>&1
LD=/var/tmp/zc-run-logs/kunit-recycle-205; mkdir -p $LD
M=/lib/modules/$(uname -r)
KO=$M/internal/net/sunrpc/svc_reply_recycle_kunit.ko.xz
FG=/sys/module/kunit/parameters/filter_glob
UNITS="nfs-server nfs-mountd nfs-idmapd nfsdcld rpc-statd rpc-gssd gssproxy"
NONE=zc-no-suite
st() { ./step.sh $LD "$@"; }
say() { echo "$(date +%T) $*"; }
filt() { printf %s "$1" > $FG; }
[ -z "$(ls -A $M/updates 2>/dev/null)" ] || { say "updates/ is not empty"; exit 1; }
[ -f $KO ] || { say "no $KO"; exit 1; }
[ "$(ss -Htn state established '( sport = :2049 )' | wc -l)" = 0 ] || { say "a client is connected"; exit 1; }
[ "$(cat /sys/kernel/kexec_crash_loaded)" = 1 ] || { say "kdump not armed"; exit 1; }
say "running: sunrpc $(cat /sys/module/sunrpc/srcversion), nfsd $(cat /sys/module/nfsd/srcversion)"
restore() {
	filt $NONE 2>/dev/null
	lsmod | grep -q '^nfsd ' && st restore-rmmod-nfsd rmmod nfsd
	st restore-kunit-off modprobe -r kunit
	st restore-nfsd modprobe nfsd
	st settled ./settled.sh apply
}
st stop-units systemctl stop $UNITS
st umount-nfsd umount /proc/fs/nfsd
st rmmod-nfsd rmmod nfsd || { say "nfsd will not unload"; restore; exit 1; }
st rmmod-kunit modprobe -r kunit || { say "kunit will not unload"; restore; exit 1; }
st kunit-on modprobe kunit enable=1 filter_glob=$NONE
st nfsd-quiet modprobe nfsd
filt '*'
st load-recycle insmod $KO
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
say "kunit-205 done"
