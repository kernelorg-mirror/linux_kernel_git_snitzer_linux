#!/bin/bash
# kunit-one.sh SRC_FILE OUTDIR: copy the main tree's SRC_FILE (a test
# module's source, e.g. net/sunrpc/xprt_kunit.c) into the build tree,
# build that directory's modules, load the module alone with kunit's
# filter open, and report each suite's totals, every "not ok" and any new
# warning.  The running kernel's other modules must be built from the same
# sources: only the test module changes.
set -u
F=${1:?usage: $0 SRC_FILE OUTDIR}; O=$(realpath -m "${2:?usage: $0 SRC_FILE OUTDIR}")
mkdir -p "$O"
M=/root/kernel/linux; B=/root/kernel/worktrees/main73-dcv12
D=$(dirname "$F"); MOD=$(basename "$F" .c)
case $(uname -r) in *.c10m.*) ;; *) echo "not c10m: $(uname -r)"; exit 1 ;; esac
[ "$(cat /sys/kernel/kexec_crash_loaded)" = 1 ] || { echo "kdump not armed"; exit 1; }
cp "$M/$F" "$B/$F"
(cd $B && make -s -j8 W=1 "$D/$MOD.o" 2>&1 | grep -E 'warning|error'; \
	make -s -j8 M="$D" modules > /dev/null 2>&1); brc=$?
(cd $B && git checkout -q -- "$F")
[ $brc = 0 ] || { echo "build failed"; exit 1; }
dmesg | wc -l > $O/dmesg0
echo "kunit10m kunit-one $MOD $O: start" > /dev/kmsg; sync
# Dependencies (nfsd, say) load under a filter that matches nothing, so
# only the module's own suites run.
modprobe kunit enable=1 filter_glob=kunit10m-no-suite || exit 1
for m in $(modprobe --show-depends "$MOD" 2>/dev/null | awk '/^insmod/ {print $2}'); do
	n=$(basename "$m"); n=${n%%.ko*}
	[ "$n" = "$MOD" ] || modprobe "$n"
done
printf %s '*' > /sys/module/kunit/parameters/filter_glob || exit 1
insmod "$B/$D/$MOD.ko" || { echo "insmod failed"; modprobe -r kunit; exit 1; }
for d in /sys/kernel/debug/kunit/*/; do
	[ -f $d/results ] && cp $d/results $O/$(basename $d)
done
rmmod "$MOD"; modprobe -r kunit
echo "kunit10m kunit-one $MOD $O: done" > /dev/kmsg
for f in $O/*; do
	[ -f "$f" ] && grep -q '^# Totals' "$f" || continue
	printf '%s: %s\n' ${f##*/} "$(grep '^# Totals' $f | tail -1)"
	grep -E '^\s*not ok|# SKIP' $f | sed 's/^/   /'
done | tee $O/summary.txt
dmesg | tail -n +$(( $(cat $O/dmesg0) + 1 )) | grep -E 'WARNING:|BUG:|Oops' | tee -a $O/summary.txt
