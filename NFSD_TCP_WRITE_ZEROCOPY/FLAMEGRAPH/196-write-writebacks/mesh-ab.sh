#!/bin/bash
# mesh-ab.sh: FLAMEGRAPH round 196, step 1 on both stacks (Mike, 25
# November: "if we can fix this to invalidate the cacheline (or
# associated pages) then we can keep commit a9b19fecebeec").  mesh-w.sh
# on F (EF5C) as t2-r1690, then on H (the record hold, sunrpc 6526) as
# t2-r1691, so the hold's 12 GB/s more memory splits into write-backs
# after the drives' reads (what only a discard could save) and DRAM
# reads (lines evicted before the drives read them).  F is put back
# after.
set -u
X=/home/serviceadmin/snitm/kernel/linux/NFSD_TCP_WRITE_ZEROCOPY/xeu-rig; cd "$X" || exit 1
. ./common.sh > /dev/null 2>&1
D=../FLAMEGRAPH/196-write-writebacks
LD=/var/tmp/zc-run-logs/mesh-ab-196; mkdir -p $LD
NSV=3B322B07C681FF4DDC51542
F=/var/tmp/zc-run-logs/sunrpc-184-bvec/stackF FSV=EF5C4F276ACB7ADF5A4CCA3
H=/var/tmp/zc-run-logs/svcstack-195-hold/stack HSV=65261B76A4CB25B674026CA
st() { ./step.sh $LD "$@"; }
say() { echo "$(date +%T) $*"; }
for n in 1690 1691; do [ -e $L/t2-r$n ] && { say "t2-r$n exists"; exit 1; }; done
[ "$(cat /sys/kernel/kexec_crash_loaded)" = 1 ] || { say "kdump not armed"; exit 1; }
[ "$(ss -Htn state established '( sport = :2049 )' | wc -l)" = 0 ] || { say "a client is connected"; exit 1; }
swapto() {	# swapto <F|H>
	local d sv
	eval d=\$$1 sv=\$${1}SV
	[ "$(cat /sys/module/sunrpc/srcversion)" = $sv ] && return 0
	st install-$sv env STACK=$d SUNRPC_KO=none ./swap-sunrpc.sh
	st settled-$sv ./settled.sh apply
	./settled.sh audit rest 2>&1 | tail -1 | grep -q 'the settled setting' ||
		{ say "after the swap to $sv: $(./settled.sh audit rest 2>&1 | tail -1)"; return 1; }
	[ "$(cat /sys/module/sunrpc/srcversion)" = $sv ] && [ "$(cat /sys/module/nfsd/srcversion)" = $NSV ] ||
		{ say "running sunrpc $(cat /sys/module/sunrpc/srcversion), nfsd $(cat /sys/module/nfsd/srcversion)"; return 1; }
	say "running sunrpc $sv, nfsd $NSV; the settled setting"
}
for r in 1690:F 1691:H; do
	n=${r%%:*} s=${r##*:}
	swapto $s || exit 1
	eval sv=\$${s}SV
	SV=$sv $D/mesh-w.sh $n > $LD/mesh-$n.out 2>&1
	say "t2-r$n $s: $(grep 'write check' $LD/mesh-$n.out | sed 's/.*write check: //')"
	say "t2-r$n $s: $(cat $L/t2-r$n/mesh-window.txt 2>/dev/null)"
	sed "s/^/t2-r$n $s: /" $L/t2-r$n/mesh-rates.txt 2>/dev/null | grep -v ' 0.0 GB/s'
done
swapto F || exit 1
say "mesh-ab all done"
