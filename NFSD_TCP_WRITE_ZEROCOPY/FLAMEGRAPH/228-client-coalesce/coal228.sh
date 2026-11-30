#!/bin/bash
# coal228.sh: FLAMEGRAPH round 228 (Mike, 30 November: "yes, start round
# 228 with the client coalescing A/B and then try registerfiles=1").
# Round 227: nothing named in the client's kernel path is left untried;
# untried are the client NIC's interrupt coalescing (mlx5's adaptive, on
# both ports: Adaptive RX on TX on, rx-usecs 8 rx-frames 128, tx-usecs 8
# tx-frames 128; settled.sh neither sets nor audits it) and fio's
# registerfiles.  Part 1: A (adaptive, as at rest) against B (adaptive
# off, rx-usecs 32 rx-frames 128 tx-usecs 32 tx-frames 128: fewer
# interrupts), A B A B, set on both client ports before each run.  Part
# 2, coalescing at rest: F0 (fio as now) against F1 (REGISTERFILES=1),
# F0 F1 F0 F1.  Every run: settled-iops.sh of nfs4k.sh at iodepth 96, and
# on the client from the load's eighth second 8 s of its mlx5 completion
# interrupts and READs (interrupts a READ).  The client's coalescing is
# put back as at rest when the script ends, however it ends.
cd /home/serviceadmin/snitm/kernel/linux/NFSD_TCP_WRITE_ZEROCOPY/xeu-rig || exit 1
. ./common.sh > /dev/null 2>&1
G=$L/coal-228; mkdir -p $G
say() { echo "$(date +%T) $*"; }
IFS_C="ens3np0 ens6np0"
REST="adaptive-rx on adaptive-tx on rx-usecs 8 rx-frames 128 tx-usecs 8 tx-frames 128"
FIXED="adaptive-rx off adaptive-tx off rx-usecs 32 rx-frames 128 tx-usecs 32 tx-frames 128"
coal() { local i; for i in $IFS_C; do $SSHC "ethtool -C $i $1" 2>&1 | grep -v 'unmodified' ; done
	$SSHC "for i in $IFS_C; do echo \"\$i: \$(ethtool -c \$i | grep -E '^Adaptive|^rx-usecs:|^tx-usecs:' | tr -s '\t\n' '  ')\"; done"; }
trap 'coal "$REST" > $G/coal-restore.txt 2>&1; say "client coalescing at rest: $(tr "\n" " " < $G/coal-restore.txt)"' EXIT
n=$(ls -d $L/t2-r[0-9]* 2>/dev/null | sed 's/.*t2-r//' | grep -E '^[0-9]+$' | sort -n | tail -1); N0=$((n + 1))
for i in $(seq $N0 $((N0 + 7))); do [ -e $L/t2-r$i ] && { say "t2-r$i exists"; exit 1; }; done
[ "$(cat /sys/module/sunrpc/srcversion)" = 7C993AE8AB6C048CA7827C0 ] || { say "sunrpc is not 7C99"; exit 1; }
cpu() { echo "$1" | awk '{ for (i = 1; i <= NF; i++) { if ($i == "IOPS") m = $(i - 2); if ($i == "busy") { k++; if (k == 1) s = $(i + 1); if (k == 2) c = $(i + 1) } } sub("%", "", s); sub("%", "", c); printf "%.2f M IOPS, server %.2f us, client %.2f us of CPU a READ", m, s / 100 * 64 / m, c / 100 * 48 / m }'; }
iops() {	# iops <arm> <n> [env...]
	local a=$1 n=$2 O=$L/t2-r$2 sp line; shift 2
	mkdir -p $O
	(
		W=$O/run/wire-sec.tsv
		for i in $(seq 1500); do [ -f $W ] && [ $(wc -l < $W) -ge 8 ] && break; sleep 0.2; done
		$SSHC "r() { awk '/^proc3 /{print \$9}' /proc/net/rpc/nfs; }
			q() { awk '/mlx5_comp/ { for (i = 2; i <= NF; i++) if (\$i ~ /^[0-9]+\$/) s += \$i; else break } END { print s }' /proc/interrupts; }
			r0=\$(r); q0=\$(q); sleep 8; r1=\$(r); q1=\$(q)
			echo \"reads \$((r1 - r0)) irqs \$((q1 - q0))\"" > $O/cirq.txt 2>&1
	) & sp=$!
	./step.sh $G iops-$n env "$@" ./settled-iops.sh run ../FLAMEGRAPH/108-4k-randread/nfs4k.sh $n:96 > $G/t2-r$n.log 2>&1
	wait $sp
	line=$(grep -E "t2-r$n 4k" $G/t2-r$n.log | tail -1)
	say "$a t2-r$n: $(cpu "$line") | $(awk '{ printf "client interrupts a READ %.3f (%.2f M/s)", $4 / $2, $4 / 8e6 }' $O/cirq.txt) | completion ms mean / p99, a; b: $(echo "$line" | grep -oE 'p99 [0-9.]+ / [0-9.]+; [0-9.]+ / [0-9.]+' | sed 's/^p99 //') | $(grep -oE 'new kernel warnings [0-9]+' $G/t2-r$n.log | tail -1)"
}
n=$N0
for a in A B A B; do
	if [ $a = A ]; then coal "$REST"; else coal "$FIXED"; fi > $G/coal-$n.txt 2>&1
	say "coalescing $a: $(tr '\n' ' ' < $G/coal-$n.txt)"
	iops $a $n COAL228=$a; n=$((n + 1))
done
coal "$REST" > $G/coal-rest.txt 2>&1; say "coalescing at rest: $(tr '\n' ' ' < $G/coal-rest.txt)"
for a in F0 F1 F0 F1; do
	if [ $a = F1 ]; then iops $a $n REGISTERFILES=1; else iops $a $n REGISTERFILES=0; fi
	grep -o 'registerfiles [0-9]' $L/t2-r$n/run/geometry.txt | head -1 | sed "s/^/  t2-r$n geometry: /"
	n=$((n + 1))
done
./settled.sh audit rest 2>&1 | tail -1
say "coal228 all done"
