#!/bin/bash
# kunit-fhcred.sh: FLAMEGRAPH round 175, the sunrpc-nfsd-export-borrow
# suite on the host with cases 43 and 44, the raised decode cred across
# real creds (Mike, 21 November: "write the fix, then the KUnit test"),
# as kunit-export.sh ran it at 20:00 (Mike: "run the borrow KUnit suite
# through step.sh"), as round 111's kunit-export.sh ran it.  The suite is
# linked into nfsd, so it runs as a test nfsd loads: nfsd from this tree
# built with CONFIG_NFSD_RTC_KUNIT_TEST off (the rtc suite must not run on
# tardis2), into $LD/nfsd-ebt.  Then: nfs units stopped, nfsd unloaded,
# kunit back with enable=1 and a filter that runs this suite only, the
# test nfsd loaded and unloaded with no service started, kunit unloaded
# before the stack's own nfsd loads, the stack put back with
# swap-sunrpc.sh (updates/'s sunrpc.ko and nfsd.ko), settled.sh apply.
# Every step through step.sh.
set -u
X=/home/serviceadmin/snitm/kernel/linux/NFSD_TCP_WRITE_ZEROCOPY/xeu-rig; cd "$X" || exit 1
. ./common.sh > /dev/null 2>&1
TREE=$(cd ../.. && pwd)
LD=/var/tmp/zc-run-logs/kunit-fhcred-175; mkdir -p $LD
KB=/lib/modules/$(uname -r)/build; U=/lib/modules/$(uname -r)/updates
S=$LD/stack; KO=$LD/nfsd-ebt/nfsd/nfsd.ko
UNITS="nfs-server nfs-mountd nfs-idmapd nfsdcld rpc-statd rpc-gssd gssproxy"
st() { ./step.sh $LD "$@"; }
say() { echo "$(date +%T) $*"; }

# the stack to put back: updates/ as it is
rm -rf $S; mkdir -p $S; cp $U/sunrpc.ko $U/nfsd.ko $S/
[ "$(modinfo -F srcversion $S/sunrpc.ko)" = "$(cat /sys/module/sunrpc/srcversion)" ] ||
	{ say "the running sunrpc is not updates/'s"; exit 1; }

# the test nfsd: this tree's fs/nfsd, the rtc suite left out
B=$LD/nfsd-ebt; rm -rf $B; mkdir -p $B/inc/linux
cp -a $TREE/fs/nfsd $B/nfsd; sed -i '/^\.PHONY: xdrgen/,$d' $B/nfsd/Makefile
cp -a $TREE/include/linux/sunrpc $B/inc/linux/
t=0; [ ! -e $KB/vmlinux ] && [ -e /sys/kernel/btf/vmlinux ] && { ln -s /sys/kernel/btf/vmlinux $KB/vmlinux; t=1; }
make -C $KB M=$B/nfsd NOSTDINC_FLAGS="-nostdinc -I$B/inc" CONFIG_NFSD_RTC_KUNIT_TEST= \
	CONFIG_NFSD_BVEC_KUNIT_TEST= CONFIG_NFSD4_BVEC_KUNIT_TEST= -j$(nproc) modules > $B/build.log 2>&1
rc=$?; [ $t = 1 ] && rm -f $KB/vmlinux
[ $rc = 0 ] || { say "test nfsd build failed: $(grep -m3 -i error $B/build.log)"; exit 1; }
say "test nfsd: $(modinfo -F srcversion $KO), warnings $(grep -c 'warning:' $B/build.log)"
nm $KO | grep -q nfsd_rtc_suite && { say "$KO links the rtc suite"; exit 1; }
nm $KO | grep -q ebt_fh_cred_other_real && nm $KO | grep -q ebt_fh_cred_override ||
	{ say "$KO lacks the new cases"; exit 1; }
[ "$(ss -Htn state established '( sport = :2049 )' | wc -l)" = 0 ] || { say "a client is connected"; exit 1; }
[ "$(cat /sys/kernel/kexec_crash_loaded)" = 1 ] || { say "kdump not armed"; exit 1; }
sync

restore() {
	st restore env STACK=$S SUNRPC_KO=none ./swap-sunrpc.sh
	st settled ./settled.sh apply
}
st stop-units systemctl stop $UNITS
st umount-nfsd umount /proc/fs/nfsd
st rmmod-nfsd rmmod nfsd || { say "nfsd will not unload"; restore; exit 1; }
st rmmod-kunit modprobe -r kunit || { restore; exit 1; }
st kunit-on modprobe kunit enable=1 filter_glob=sunrpc-nfsd-export-borrow
st insmod-suite insmod $KO
dmesg > $LD/dmesg.after-suite
cp /sys/kernel/debug/kunit/sunrpc-nfsd-export-borrow/results $LD/results 2>/dev/null
st rmmod-suite rmmod nfsd
st kunit-off modprobe -r kunit
restore
grep -E '^\s*(ok|not ok) ' $LD/results
n=$(grep -n 'Subtest: sunrpc-nfsd-export-borrow' $LD/dmesg.after-suite | tail -1 | cut -d: -f1)
[ -n "$n" ] || { say "the suite did not run"; exit 1; }
say "warnings in the suite's run: $(tail -n +$n $LD/dmesg.after-suite | grep -cE 'WARNING:|BUG:|Oops')"
say "kunit-fhcred done: sunrpc $(cat /sys/module/sunrpc/srcversion), nfsd $(cat /sys/module/nfsd/srcversion)"
