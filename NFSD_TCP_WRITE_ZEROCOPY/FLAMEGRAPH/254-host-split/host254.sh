#!/bin/bash
# host254.sh <first run>: FLAMEGRAPH round 254, which host's sampling
# lifts a READ pass (Mike, 2 December: "yes, run the host split now").
# Round 253: prof-read.sh's sampling on both hosts lifted each pass,
# 81.26 GB/s on average against 79.79 plain.  Arms, each a read-check.sh
# at RUNTIME=55 with twoport.sh's trim, N S C N C S N S C:
#   N  nothing sampled
#   S  the server only: prof-read.sh's perf record -a -g -e cycles -c
#      2000000 and its perf stat on nfsd's CPUs and the rings'
#   C  the client only: prof-read.sh's perf record -a -g -e cycles -c
#      3600000 and its perf stat -a
# each from the load's 25th second for 8 s, as prof-read.sh, the data
# discarded.  Every pass also runs round 238's sampler of each drive's
# sectors read every second, so persec254.awk shows whether a lift sits
# in the 8 s window or across the whole load.
set -u
X=/home/serviceadmin/snitm/kernel/linux/NFSD_TCP_WRITE_ZEROCOPY/xeu-rig; cd "$X" || exit 1
. ./common.sh > /dev/null 2>&1
R=$X/../FLAMEGRAPH/254-host-split G=$L/host-254; mkdir -p $G
say() { echo "$(date +%T) $*"; }
sampler() {	# round 238's: each drive's reads and sectors, every second
	local f=$1 t d r s
	printf 't\tdev\treads\tsectors\n' > $f
	while :; do
		t=$(date +%s.%N)
		for d in 0 1 2 3 4 5 6 7; do
			read -r r _ s _ < /sys/block/nvme${d}n1/stat
			printf '%s\tnvme%s\t%s\t%s\n' $t $d $r $s
		done >> $f
		sleep 1
	done
}
n=${1:?host254.sh <first run number>}
for i in $(seq $n $((n + 8))); do [ -e $L/t2-r$i ] && { say "t2-r$i exists"; exit 1; }; done
for a in N S C N C S N S C; do
	O=$L/t2-r$n; mkdir -p $O
	(
		W=$O/run/wire-sec.tsv
		for i in $(seq 3000); do [ -f $W ] && [ $(wc -l < $W) -ge 25 ] && break; sleep 0.2; done
		date +%s.%N > $G/window-$n.txt
		case $a in
		S)	perf record -q -N -a -g -e cycles -c 2000000 -o /dev/shm/zc-254.data -- sleep 8 > /dev/null 2>&1 & p1=$!
			perf stat -x, -C 8-55 -e cycles -o $G/stat-$n-nfsd.txt -- sleep 8 > /dev/null 2>&1 & p2=$!
			perf stat -x, -C 0-7,56-63 -e cycles -o $G/stat-$n-rings.txt -- sleep 8 > /dev/null 2>&1 & p3=$!
			wait $p1 $p2 $p3; rm -f /dev/shm/zc-254.data ;;
		C)	$SSHC "perf record -q -N -a -g -e cycles -c 3600000 -o /dev/shm/zc-254.data -- sleep 8 > /dev/null 2>&1 & p=\$!
				perf stat -x, -a -e cycles -o /dev/shm/zc-254.stat -- sleep 8 > /dev/null 2>&1 & q=\$!
				wait \$p \$q; cat /dev/shm/zc-254.stat; rm -f /dev/shm/zc-254.data /dev/shm/zc-254.stat" > $G/stat-$n-client.txt 2>&1 ;;
		esac
	) & wp=$!
	sampler $G/samples-$n.tsv & sp=$!
	RUNTIME=55 ./read-check.sh $n > $G/t2-r$n.log 2>&1
	kill $sp; wait $sp 2> /dev/null; wait $wp
	dr=$(grep -h 'drives of' $O/run/drives.txt 2>/dev/null | sed 's/drives of \(.\) .*reading \([0-9.]* to [0-9.]*\).*/\1 \2/' | paste -sd',')
	ps=$(awk -v w=$(cat $G/window-$n.txt 2>/dev/null || echo 0) -f $R/persec254.awk $G/samples-$n.tsv)
	say "$a t2-r$n: $(grep -h 'read check' $G/t2-r$n.log | tail -1 | sed 's/.*read check: //') | drives $dr | $ps"
	n=$((n + 1))
done
./settled.sh audit rest 2>&1 | tail -1
say "host254 all done"
