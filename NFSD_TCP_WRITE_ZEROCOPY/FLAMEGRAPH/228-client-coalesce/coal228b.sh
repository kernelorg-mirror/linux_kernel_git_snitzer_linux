#!/bin/bash
# coal228b.sh: FLAMEGRAPH round 228, part 3 (Mike, 30 November: "ok try
# 64 in this round too though adaptive seems like a solid default so
# we'll need to see a solid win to justify hardcoding some magic
# number").  Part 1's B (adaptive off, 32 us) took more of the client's
# interrupts a READ than adaptive (0.371 against 0.255 to 0.300), so
# adaptive coalesces more than 32 us at this load.  C: adaptive off,
# rx-usecs 64 rx-frames 256 tx-usecs 64 tx-frames 256, against A
# (adaptive, as at rest), A C A C, once coal228.sh is done; the same
# runs and counts as its part 1, and the client's coalescing put back as
# at rest when the script ends.
cd /home/serviceadmin/snitm/kernel/linux/NFSD_TCP_WRITE_ZEROCOPY/xeu-rig || exit 1
. ./common.sh > /dev/null 2>&1
until grep -q 'coal228 all done' /var/tmp/zc-run-logs/coal228.out; do sleep 20; done
G=$L/coal-228; mkdir -p $G
say() { echo "$(date +%T) $*"; }
say "coal228 done"
IFS_C="ens3np0 ens6np0"
REST="adaptive-rx on adaptive-tx on rx-usecs 8 rx-frames 128 tx-usecs 8 tx-frames 128"
C64="adaptive-rx off adaptive-tx off rx-usecs 64 rx-frames 256 tx-usecs 64 tx-frames 256"
coal() { local i; for i in $IFS_C; do $SSHC "ethtool -C $i $1" 2>&1 | grep -v 'unmodified' ; done
	$SSHC "for i in $IFS_C; do echo \"\$i: \$(ethtool -c \$i | grep -E '^Adaptive|^rx-usecs:|^rx-frames:|^tx-usecs:' | tr -s '\t\n' '  ')\"; done"; }
trap 'coal "$REST" > $G/coalb-restore.txt 2>&1; say "client coalescing at rest: $(tr "\n" " " < $G/coalb-restore.txt)"' EXIT
n=$(ls -d $L/t2-r[0-9]* 2>/dev/null | sed 's/.*t2-r//' | grep -E '^[0-9]+$' | sort -n | tail -1); N0=$((n + 1))
for i in $(seq $N0 $((N0 + 3))); do [ -e $L/t2-r$i ] && { say "t2-r$i exists"; exit 1; }; done
cpu() { echo "$1" | awk '{ for (i = 1; i <= NF; i++) { if ($i == "IOPS") m = $(i - 2); if ($i == "busy") { k++; if (k == 1) s = $(i + 1); if (k == 2) c = $(i + 1) } } sub("%", "", s); sub("%", "", c); printf "%.2f M IOPS, server %.2f us, client %.2f us of CPU a READ", m, s / 100 * 64 / m, c / 100 * 48 / m }'; }
iops() {	# iops <arm> <n>
	local a=$1 n=$2 O=$L/t2-r$2 sp line
	mkdir -p $O
	(
		W=$O/run/wire-sec.tsv
		for i in $(seq 1500); do [ -f $W ] && [ $(wc -l < $W) -ge 8 ] && break; sleep 0.2; done
		$SSHC "r() { awk '/^proc3 /{print \$9}' /proc/net/rpc/nfs; }
			q() { awk '/mlx5_comp/ { for (i = 2; i <= NF; i++) if (\$i ~ /^[0-9]+\$/) s += \$i; else break } END { print s }' /proc/interrupts; }
			r0=\$(r); q0=\$(q); sleep 8; r1=\$(r); q1=\$(q)
			echo \"reads \$((r1 - r0)) irqs \$((q1 - q0))\"" > $O/cirq.txt 2>&1
	) & sp=$!
	./step.sh $G iops-$n env COAL228=$a ./settled-iops.sh run ../FLAMEGRAPH/108-4k-randread/nfs4k.sh $n:96 > $G/t2-r$n.log 2>&1
	wait $sp
	line=$(grep -E "t2-r$n 4k" $G/t2-r$n.log | tail -1)
	say "$a t2-r$n: $(cpu "$line") | $(awk '{ printf "client interrupts a READ %.3f (%.2f M/s)", $4 / $2, $4 / 8e6 }' $O/cirq.txt) | completion ms mean / p99, a; b: $(echo "$line" | grep -oE 'p99 [0-9.]+ / [0-9.]+; [0-9.]+ / [0-9.]+' | sed 's/^p99 //') | $(grep -oE 'new kernel warnings [0-9]+' $G/t2-r$n.log | tail -1)"
}
n=$N0
for a in A C A C; do
	if [ $a = A ]; then coal "$REST"; else coal "$C64"; fi > $G/coalb-$n.txt 2>&1
	say "coalescing $a: $(tr '\n' ' ' < $G/coalb-$n.txt)"
	iops $a $n; n=$((n + 1))
done
./settled.sh audit rest 2>&1 | tail -1
say "coal228b all done"
