#!/bin/bash
# kunit-all.sh: FLAMEGRAPH round 175, every KUnit suite of the series on
# the host (Mike, 22 November: "please run all Kunit test suites.. which
# may cause a crash.. so please check this report against Kunit tests
# from David Flynn"), after the two test fixes from his report
# (c029c67a3f285, 97aadad89814a).  The plan for a crash or a failure is
# HANDOFF-kunit-all.md.  Every step through step.sh, one command a step.
#
# The suites built from the tree: sunrpc's six (build-sunrpc.sh into
# $SR, their sunrpc.ko AAC8D247BDF5AB573764F3A, the one running) and
# nfsd's: nfsd_bvec_kunit and nfsd4_bvec_kunit (build-nfsd.sh into $ND,
# against nfsd FDC929E3275B75DD934AAAC, the one in updates/), and the two
# linked into that nfsd.ko (sunrpc-nfsd-export-borrow, sunrpc-nfsd-rtc),
# which run as it loads.  Those outside sunrpc and nfsd are the rpm's
# own: nothing in net/core, fs/iomap, fs/nfs or lib has changed since
# build 546's source (ee747d2be4576).
#
# kunit is reloaded enable=1 with a filter that matches no suite; nfsd
# loads under it, so its own suites do not run then.  Each suite module
# is then loaded with filter_glob='*' and unloaded, its results copied
# from debugfs first; the nfsd-linked suites by reloading nfsd with the
# filter naming each; sunrpc_svc_rtc last.  Then kunit unloaded, the
# stack put back from updates/ (swap-sunrpc.sh STACK=), settled.sh apply.
set -u
X=/home/serviceadmin/snitm/kernel/linux/NFSD_TCP_WRITE_ZEROCOPY/xeu-rig; cd "$X" || exit 1
. ./common.sh > /dev/null 2>&1
LD=/var/tmp/zc-run-logs/kunit-all-175; mkdir -p $LD/results
U=/lib/modules/$(uname -r)/updates
SR=/var/tmp/zc-run-logs/sunrpc-kunit-fix/sunrpc
ND=/var/tmp/zc-run-logs/nfsd-175-fhreal/nfsd
S=$LD/stack
FG=/sys/module/kunit/parameters/filter_glob
UNITS="nfs-server nfs-mountd nfs-idmapd nfsdcld rpc-statd rpc-gssd gssproxy"
NONE=zc-no-suite
st() { ./step.sh $LD "$@"; }
say() { echo "$(date +%T) $*"; }
keep() {	# keep <tag>: the suites' results while their module is loaded
	local d
	for d in /sys/kernel/debug/kunit/*/; do
		[ -f $d/results ] && cp $d/results $LD/results/$1.$(basename $d) 2>/dev/null
	done
	dmesg > $LD/dmesg.$1
}
summ() {	# summ <tag>
	local f
	for f in $LD/results/$1.*; do
		[ -f $f ] || continue
		printf '  %s: %s\n' "${f##*/}" "$(grep -E '^# Totals' $f | tail -1)"
		grep -E '^\s*not ok ' $f | sed 's/^/    /'
	done
}
# no newline: filter_glob keeps it, and "*\n" matches no suite
filt() { printf %s "$1" > $FG; }
run_mod() {	# run_mod <tag> <insmod|modprobe> <module>
	local tag=$1 how=$2 m=$3
	filt '*'
	st load-$tag $how $m || { say "$tag: $how failed"; filt $NONE; return; }
	keep $tag
	filt $NONE
	st unload-$tag rmmod $(basename $m .ko)
	summ $tag
}

for k in $SR/xdr_kunit.ko $SR/cache_kunit.ko $SR/svcauth_unix_kunit.ko $SR/svc_pool_kunit.ko \
	 $SR/svcsock_kunit.ko $SR/svc_rtc_kunit.ko $ND/nfsd_bvec_kunit.ko $ND/nfsd4_bvec_kunit.ko; do
	[ -e $k ] || { say "no $k"; exit 1; }
done
[ "$(modinfo -F srcversion $SR/sunrpc.ko)" = "$(cat /sys/module/sunrpc/srcversion)" ] ||
	{ say "the suites' sunrpc is not the running one"; exit 1; }
[ "$(modinfo -F srcversion $U/nfsd.ko)" = FDC929E3275B75DD934AAAC ] ||
	{ say "updates/'s nfsd is not FDC929E3275B75DD934AAAC"; exit 1; }
[ "$(ss -Htn state established '( sport = :2049 )' | wc -l)" = 0 ] || { say "a client is connected"; exit 1; }
[ "$(cat /sys/kernel/kexec_crash_loaded)" = 1 ] || { say "kdump not armed"; exit 1; }
rm -rf $S; mkdir -p $S; cp $U/sunrpc.ko $U/nfsd.ko $S/
say "running: sunrpc $(cat /sys/module/sunrpc/srcversion), nfsd $(cat /sys/module/nfsd/srcversion), tree $(git -C $X rev-parse --short=13 HEAD)"
sync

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
[ "$(cat /sys/module/nfsd/srcversion)" = FDC929E3275B75DD934AAAC ] || { say "nfsd $(cat /sys/module/nfsd/srcversion)"; restore; exit 1; }

# The least likely to touch the host first; the real sockets on lo later.
run_mod xdr insmod $SR/xdr_kunit.ko
run_mod cache insmod $SR/cache_kunit.ko
run_mod svcauth insmod $SR/svcauth_unix_kunit.ko
run_mod overlong modprobe overlong_symbol_kunit
run_mod rxloan modprobe rx_loan_kunit
run_mod dionowait modprobe dio_nowait_kunit
run_mod localio modprobe localio_cpu_kunit
run_mod nfsdbvec insmod $ND/nfsd_bvec_kunit.ko
run_mod nfsd4bvec insmod $ND/nfsd4_bvec_kunit.ko
run_mod svcpool insmod $SR/svc_pool_kunit.ko
run_mod svcsock insmod $SR/svcsock_kunit.ko

# nfsd's linked suites, one nfsd load each
for g in sunrpc-nfsd-export-borrow sunrpc-nfsd-rtc; do
	st rmmod-nfsd-$g rmmod nfsd
	filt $g
	st load-nfsd-$g modprobe nfsd
	keep nfsd-$g
	filt $NONE
	summ nfsd-$g
done

# The suite that took the host down on 17 November, its teardown fixed.
run_mod svcrtc insmod $SR/svc_rtc_kunit.ko

restore
n=$(grep -cE 'WARNING:|BUG:|Oops' <(dmesg | sed -n "/zc-step stop-units: start/,\$p"))
say "kernel warnings since the first step: $n"
say "kunit-all done: sunrpc $(cat /sys/module/sunrpc/srcversion), nfsd $(cat /sys/module/nfsd/srcversion)"
