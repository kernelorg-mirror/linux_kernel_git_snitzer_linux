#!/bin/bash
# [SKIP="tag ..."] run.sh OUTDIR: every KUnit suite of the NFSD_TCP_WRITE_ZEROCOPY series
# and of David Flynn's 10M-IOPS work on the running kernel, one module at
# a time.  The plan, the expectations and what to do on a crash are in
# README.md beside this script.
#
# kunit is loaded enable=1 with a filter that matches no suite, so a suite
# runs only when its module loads with filter_glob='*'.  Modules come out
# with rmmod: modprobe -r would also unload kunit once nothing uses it,
# and a later module would load it again with no filter.  The suites linked
# into nfsd.ko run by reloading nfsd with the filter naming them.  Each
# step writes "kunit10m <step>: start" to the kernel log and syncs before
# it runs, so the last such line names the step a crash took the host in.
set -u
O=$(realpath -m "${1:?usage: $0 OUTDIR}"); mkdir -p "$O/results"
L=$O/steps.log
FG=/sys/module/kunit/parameters/filter_glob
NONE=kunit10m-no-suite
UNITS="nfs-server nfs-mountd nfs-idmapd nfsdcld rpc-statd rpc-gssd gssproxy"

say() { echo "$(date +%T) $*" | tee -a "$L"; }
step() {	# step NAME CMD...
	local n=$1 rc; shift
	echo "kunit10m $n: start" > /dev/kmsg
	say "start $n: $*"; sync
	"$@" >> "$O/$n.out" 2>&1; rc=$?
	echo "kunit10m $n: done rc=$rc" > /dev/kmsg
	say "done  $n rc=$rc"
	return $rc
}
# no newline: filter_glob keeps it, and "*\n" matches no suite
filt() { printf %s "$1" > $FG || { say "cannot set filter_glob: is kunit loaded?"; exit 1; }; }
keep() {	# keep TAG: the results of every suite that ran, while loaded
	local d
	for d in /sys/kernel/debug/kunit/*/; do
		[ -f "$d/results" ] && cp "$d/results" "$O/results/$1.$(basename "$d")" 2>/dev/null
	done
}
summ() {	# summ TAG
	local f
	for f in "$O"/results/$1.*; do
		[ -f "$f" ] || continue
		printf '  %s: %s\n' "${f##*/}" "$(grep -E '^# Totals' "$f" | tail -1)" | tee -a "$L"
		grep -E '^\s*not ok ' "$f" | sed 's/^/    /' | tee -a "$L"
	done
}
run_mod() {	# run_mod TAG MODULE; a TAG named in SKIP does not run
	case " ${SKIP:-} " in *" $1 "*) say "skip $1 ($2): in SKIP"; return ;; esac
	filt '*'
	step load-$1 modprobe $2 || { say "$1: modprobe $2 failed"; filt $NONE; return; }
	keep $1
	filt $NONE
	step unload-$1 rmmod $2
	summ $1
}
run_nfsd() {	# run_nfsd TAG GLOB: the suites linked into nfsd.ko
	lsmod | grep -q '^nfsd ' && step rmmod-nfsd-$1 rmmod nfsd
	filt "$2"
	step load-nfsd-$1 modprobe nfsd
	keep nfsd-$1
	filt $NONE
	step unload-nfsd-$1 rmmod nfsd
	summ nfsd-$1
}

case $(uname -r) in *.c10m.*) ;; *) say "not the c10m kernel: $(uname -r)"; exit 1 ;; esac
[ "$(cat /sys/kernel/kexec_crash_loaded)" = 1 ] || { say "kdump not armed"; exit 1; }
awk '$3 ~ /^nfs4?$/ { f = 1 } END { exit !f }' /proc/mounts && { say "an NFS mount is present"; exit 1; }
[ "$(ss -Htn state established '( sport = :2049 )' | wc -l)" = 0 ] || { say "a client is connected"; exit 1; }
say "kernel $(uname -r), $(nproc) CPUs, $(ls -d /sys/devices/system/node/node* | wc -l) node(s), PAGE_SIZE $(getconf PAGESIZE)"
dmesg | wc -l > "$O/dmesg0"

systemctl stop $UNITS 2> /dev/null
mountpoint -q /proc/fs/nfsd && umount /proc/fs/nfsd
lsmod | grep -q '^nfsd ' && { step rmmod-nfsd modprobe -r nfsd || { say "nfsd will not unload"; exit 1; }; }
lsmod | grep -q '^kunit ' && { step rmmod-kunit modprobe -r kunit || { say "kunit will not unload"; exit 1; }; }
step kunit-on modprobe kunit enable=1 filter_glob=$NONE || exit 1
# nfsd under the filter that matches nothing: the modules that need it
# below do not run its linked suites; run_nfsd runs them, once each.
step nfsd-quiet modprobe nfsd || exit 1

# No sockets first.
run_mod xdr xdr_kunit
run_mod cache cache_kunit
run_mod svcauth svcauth_unix_kunit
run_mod authunix auth_unix_kunit
run_mod recycle svc_reply_recycle_kunit
run_mod sched sched_kunit
run_mod xprtslot xprt_slot_kunit
run_mod dionowait dio_nowait_kunit
run_mod rxloan rx_loan_kunit
# The NFS client's suites.
run_mod v3trunkaddr nfs_v3_trunkaddr_kunit
run_mod v4trunk nfs4_trunk_kunit
run_mod dsinline nfs_ds_inline_kunit
run_mod dsync nfs_direct_dsync_kunit
run_mod nowaitauto nfs_nowait_auto_kunit
run_mod fsynccommit nfs_fsync_commit_kunit
run_mod delegtime nfs_fsync_deleg_time_kunit
run_mod directwcc nfs_direct_wcc_kunit
run_mod localio localio_cpu_kunit
run_mod nfs4slot nfs4_slot_kunit
# Real sockets on lo.
run_mod xprt xprt_kunit
run_mod nfsdbvec nfsd_bvec_kunit
# nfsd4_q35_session_replay_test makes sessions in nfsd's state: nfsd up.
step nfsd-up systemctl start nfs-server
run_mod nfsd4bvec nfsd4_bvec_kunit
step nfsd-down systemctl stop $UNITS
mountpoint -q /proc/fs/nfsd && umount /proc/fs/nfsd
run_mod svcpool svc_pool_kunit
run_mod svcsock svcsock_kunit
# Linked into nfsd.ko.
step rmmod-nfsd-quiet rmmod nfsd
run_nfsd borrow 'sunrpc-nfsd-export-borrow'
run_nfsd fslocs 'sunrpc-nfsd4-fs-locations'
run_nfsd rtc 'sunrpc-nfsd-rtc*'
run_nfsd threads 'sunrpc-nfsd-threads'
# Last: the suite that took tardis2 down on 17 November.
run_mod svcrtc svc_rtc_kunit

filt $NONE
step kunit-off modprobe -r kunit
dmesg | tail -n +"$(( $(cat "$O/dmesg0") + 1 ))" > "$O/dmesg.txt"
say "dmesg WARNING/BUG/Oops lines: $(grep -cE 'WARNING:|BUG:|Oops' "$O/dmesg.txt")"
{
	echo "== totals"
	for f in "$O"/results/*; do
		printf '%s: %s\n' "${f##*/}" "$(grep -E '^# Totals' "$f" | tail -1)"
	done
	echo "== not ok"
	grep -HE '^\s*not ok ' "$O"/results/* | sed "s|$O/results/||"
} > "$O/summary.txt"
say "ALL DONE"
