#!/bin/bash
# svcsock-one.sh OUTDIR: build svcsock_kunit.ko from the main tree's
# net/sunrpc/svcsock_kunit.c in the build tree, then load it alone with
# kunit's filter open, and report each suite's totals, every "not ok" and
# any new warning.  For step 3 of README.md: the running sunrpc must be
# the one built from the same net/sunrpc (only the test module changes).
set -u
O=$(realpath -m "${1:?usage: $0 OUTDIR}"); mkdir -p "$O"
M=/root/kernel/linux; B=/root/kernel/worktrees/main73-dcv12
case $(uname -r) in *.c10m.*) ;; *) echo "not c10m: $(uname -r)"; exit 1 ;; esac
[ "$(cat /sys/kernel/kexec_crash_loaded)" = 1 ] || { echo "kdump not armed"; exit 1; }
cp $M/net/sunrpc/svcsock_kunit.c $B/net/sunrpc/svcsock_kunit.c
(cd $B && make -s -j8 W=1 net/sunrpc/svcsock_kunit.o 2>&1 | grep -E 'warning|error'; \
	make -s -j8 M=net/sunrpc modules > /dev/null 2>&1); brc=$?
(cd $B && git checkout -q -- net/sunrpc/svcsock_kunit.c)
[ $brc = 0 ] || { echo "build failed"; exit 1; }
dmesg | wc -l > $O/dmesg0
echo "kunit10m svcsock-one $O: start" > /dev/kmsg; sync
modprobe kunit enable=1 filter_glob='*' || exit 1
insmod $B/net/sunrpc/svcsock_kunit.ko || { echo "insmod failed"; modprobe -r kunit; exit 1; }
for d in /sys/kernel/debug/kunit/*/; do
	[ -f $d/results ] && cp $d/results $O/$(basename $d)
done
rmmod svcsock_kunit; modprobe -r kunit
echo "kunit10m svcsock-one $O: done" > /dev/kmsg
for f in $O/sunrpc-*; do
	printf '%s: %s\n' ${f##*/} "$(grep '^# Totals' $f | tail -1)"
	grep -E '^\s*not ok' $f | sed 's/^/   /'
done | tee $O/summary.txt
dmesg | tail -n +$(( $(cat $O/dmesg0) + 1 )) | grep -E 'WARNING:|BUG:|Oops' | tee -a $O/summary.txt
