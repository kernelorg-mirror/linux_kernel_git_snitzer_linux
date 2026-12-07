#!/bin/bash
# prize249.sh <run> [cal|pass]...: FLAMEGRAPH round 249, what the
# client's receive copy would gain from being made while the data is
# still in the L3 (Mike, 2 December: "have 249 measure the potential
# prize").  Round 248: memcpy is 37.2 us a 256 KiB READ, about 7 GB/s.
#
# cal: copy249 on the idle client, CPU 4 (node 0, port a's NIC's node),
#   256 KiB copies with rep movsb, source and destination each from
#   DRAM (a 2 GiB pool) or the L3 (16 MiB), 3 s each.
# pass: a READ pass (read-check.sh <run>) with, on the client, three
#   8 s windows from the load's 25th second, two offcore-response
#   events each (the core has two such counters), sampled every 50,000
#   lines and charged to the symbol running: the lines a READ brought
#   to the core from the L3 and from beyond it (local DRAM, the other
#   socket), and the destination's RFOs, in memcpy and elsewhere.
#   reads_to_core counts the prefetchers' lines too, so rep movsb's
#   streamer is seen.  A 256 KiB payload is 4096 lines.
set -u
n=${1:?prize249.sh <run> [cal|pass]...}; shift
STEPS=${*:-cal pass}
R=$(cd "$(dirname "$0")" && pwd)
X=$R/../../xeu-rig; cd $X || exit 1
. ./common.sh > /dev/null 2>&1
say() { echo "$(date +%T) $*"; }
O=$L/t2-r$n P=50000
CB=/root/zc-ckern/copy249

cal() {
	$SSHC "cat > $CB.c && gcc -O2 -Wall -o $CB $CB.c" < $R/copy249.c || return 1
	mkdir -p $O
	{
		echo "source destination ns_a_256KiB_copy GB/s (CPU 4, rep movsb, idle client)"
		for c in "DRAM DRAM 2048 2048" "L3 DRAM 16 2048" "DRAM L3 2048 16" "L3 L3 16 16"; do
			set -- $c
			echo "$1 $2 $($SSHC "$CB 4 $3 $4 3")"
		done
	} > $O/cal.txt
	say "cal: $O/cal.txt"; cat $O/cal.txt
}

pass() {
	[ -e $O/run ] && { say "t2-r$n has run already"; return 1; }
	mkdir -p $O
	(
		W=$O/run/wire-sec.tsv
		for i in $(seq 3000); do [ -f $W ] && [ $(wc -l < $W) -ge 25 ] && break; sleep 0.2; done
		w=0
		for ev in "ocr.reads_to_core.l3_hit ocr.reads_to_core.l3_miss" \
			  "ocr.reads_to_core.l3_miss_local ocr.reads_to_core.remote" \
			  "ocr.demand_rfo.l3_hit ocr.demand_rfo.l3_miss"; do
			w=$((w + 1)); set -- $ev
			$SSHC "r() { awk '/^proc3 /{print \$9}' /proc/net/rpc/nfs; }
				perf record -q -a -c $P -e $1 -e $2 -o /dev/shm/c249-$w.data -- sleep 8 > /dev/null 2>&1 & p=\$!
				sleep 0.3; r0=\$(r); sleep 7.4; r1=\$(r); wait \$p
				echo \$((r1 - r0)) \$(echo 'scale=3; 8 / 7.4' | bc)" > $O/w$w-reads.txt 2>&1
			sleep 1
		done
	) & sp=$!
	RUNTIME=${RUNTIME:-55} ./read-check.sh $n > $O.log 2>&1
	wait $sp
	for w in 1 2 3; do
		# reads in 7.4 s of the 8 s recorded, scaled to the 8 s
		local rr=$(awk '{printf "%d", $1 * $2}' $O/w$w-reads.txt)
		$SSHC "perf script -F event,ip,sym -i /dev/shm/c249-$w.data 2>/dev/null; rm -f /dev/shm/c249-$w.data" |
			awk -v reads=$rr -v period=$P -f $R/lines249.awk
	done > $O/lines.txt
	say "t2-r$n: $(grep 'read check' $O.log | tail -1 | sed 's/.*read check: //')"
	cat $O/lines.txt
}

for s in $STEPS; do $s; done
say "prize249 all done"
