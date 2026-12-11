#!/bin/bash
# nfsd-suite.sh GLOB OUTDIR: run the KUnit suites linked into nfsd.ko that
# GLOB names, from the nfsd.ko in the build tree (built from the main
# tree's fs/nfsd by the caller: make M=fs/nfsd modules).  The NFS server
# must be stopped; nfsd is loaded with the filter set and unloaded after.
set -u
G=${1:?usage: $0 GLOB OUTDIR}; O=$(realpath -m "${2:?usage: $0 GLOB OUTDIR}")
mkdir -p "$O"
B=/root/kernel/worktrees/main73-dcv12
FG=/sys/module/kunit/parameters/filter_glob
case $(uname -r) in *.c10m.*) ;; *) echo "not c10m: $(uname -r)"; exit 1 ;; esac
[ "$(cat /sys/kernel/kexec_crash_loaded)" = 1 ] || { echo "kdump not armed"; exit 1; }
systemctl is-active -q nfs-server && { echo "nfs-server is running"; exit 1; }
mountpoint -q /proc/fs/nfsd && umount /proc/fs/nfsd
lsmod | grep -q '^nfsd ' && { rmmod nfsd || { echo "nfsd will not unload"; exit 1; }; }
lsmod | grep -q '^kunit ' || modprobe kunit enable=1 filter_glob=kunit10m-no-suite || exit 1
printf %s kunit10m-no-suite > $FG || exit 1
for m in $(modprobe --show-depends nfsd 2>/dev/null | awk '/^insmod/ {print $2}'); do
	n=$(basename "$m"); n=${n%%.ko*}
	[ "$n" = nfsd ] || modprobe "$n"
done
dmesg | wc -l > $O/dmesg0
echo "kunit10m nfsd-suite $G $O: start" > /dev/kmsg; sync
printf %s "$G" > $FG || exit 1
insmod $B/fs/nfsd/nfsd.ko || { echo "insmod nfsd failed"; printf %s kunit10m-no-suite > $FG; exit 1; }
for d in /sys/kernel/debug/kunit/*/; do
	[ -f $d/results ] && cp $d/results $O/$(basename $d)
done
printf %s kunit10m-no-suite > $FG
rmmod nfsd
echo "kunit10m nfsd-suite $G $O: done" > /dev/kmsg
for f in $O/*; do
	[ -f "$f" ] && grep -q '^# Totals' "$f" || continue
	printf '%s: %s\n' ${f##*/} "$(grep '^# Totals' $f | tail -1)"
	grep -E '^\s*not ok|# SKIP' $f | sed 's/^/   /'
done | tee $O/summary.txt
dmesg | tail -n +$(( $(cat $O/dmesg0) + 1 )) | grep -E 'WARNING:|BUG:|Oops' | tee -a $O/summary.txt
