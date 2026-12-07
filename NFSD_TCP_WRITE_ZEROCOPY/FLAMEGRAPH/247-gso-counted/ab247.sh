#!/bin/bash
# ab247.sh: FLAMEGRAPH round 247, round 244's A/B again in counted
# cycles (Mike, 2 December: "do both", after round 246).  READ passes
# at GSO 64 and 256 KiB in turns, two each, through prof-read.sh
# (perf record -e cycles -c 2000000, round 245), each with its idle
# loop split by round 246's idle246.awk: the stages a READ at each size
# with the interrupts on idle CPUs apart.  xeu 472A (kmod-xsight
# Release 18) stays loaded; the 64 KiB passes hold the ports'
# GSO with EXP_GSO_MAX, and the last pass is at the settled 256 KiB.
set -u
X=/home/serviceadmin/snitm/kernel/linux/NFSD_TCP_WRITE_ZEROCOPY/xeu-rig; cd "$X" || exit 1
. ./common.sh > /dev/null 2>&1
F=$X/../FLAMEGRAPH G=$L/ab-247; mkdir -p $G
say() { echo "$(date +%T) $*"; }
[ "$(cat /sys/kernel/kexec_crash_loaded)" = 1 ] || { say "kdump not armed"; exit 1; }
[ "$(cat /sys/module/xeu/srcversion)" = 472A716266D88909837422C ] || { say "xeu is not 472A"; exit 1; }
gso() { ip -d link show ${PDEVS[a]} | grep -oE 'gso_ipv4_max_size [0-9]+' | awk '{print $2}'; }
finish() { unset EXP_GSO_MAX; ./settled.sh apply > $G/apply-end.txt 2>&1; say "back: GSO $(gso), $(tail -1 $G/apply-end.txt)"; }
n=${1:?ab247.sh <first run number>}
for s in 65536 262144 65536 262144; do
	[ -e $L/t2-r$n ] && { say "t2-r$n exists"; break; }
	if [ $s = 262144 ]; then unset EXP_GSO_MAX; else export EXP_GSO_MAX=$s; fi
	./settled.sh apply > $G/apply-$n.txt 2>&1
	[ "$(gso)" = $s ] || { say "port a is not at GSO $s; stop"; break; }
	KEEP_DATA=1 ./prof-read.sh $n "GSO $s" > $G/t2-r$n.out 2>&1
	O=$L/t2-r$n D=/dev/shm/zc-s-$n.data
	perf script --kallsyms=/proc/kallsyms -i $D -F comm,cpu,ip,sym,symoff 2>/dev/null |
		awk -v reads=$(awk '{print $2}' $O/prof-window.txt) -v period=2000000 -v out=$O \
		    -f $F/246-idle-loop/idle246.awk > $O/idle.txt
	rm -f $D
	say "GSO $s $(grep -E '^[0-9:]+ t2-r' $G/t2-r$n.out | sed 's/^[0-9:]* //')"
	say "  $(grep -E 'server:' $G/t2-r$n.out | sed 's/^[0-9:]* //')"
	say "  $(grep -E 'k cycles a READ, profile' $G/t2-r$n.out | sed 's/^[0-9:]* //')"
	n=$((n + 1))
done
finish
say "ab247 all done"
