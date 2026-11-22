#!/bin/bash
# profile-llc.sh <n> [iodepth]: FLAMEGRAPH round 176, where the server's
# last-level cache read misses come from (Mike, 22 November: "yes, run
# the LLC-miss profile first"), round 175's ask: 140 LLC read misses
# and 320 L2 refills a READ, about 9 KB from memory for each 4 KiB READ.
# One settled-iops.sh run of nfs4k.sh <n>:<iodepth> (96), as round 160's
# profile.sh, and from the load's eighth second 8 s of two perf records
# -a -g on the server, each sampling every Nth event (tardis2 has no
# SPE, so a sample names code, with a PMU's skid of a few instructions,
# not the data address):
# - ll_cache_miss_rd, every 20011th (/dev/shm/zc-s176-<n>-llc.data)
# - l2d_cache_refill, every 50021st (/dev/shm/zc-s176-<n>-l2.data)
# beside 8 s of perf stat -a -A of both and cycles, the READs counted
# over the same window.  A sample is <period> events, so samples x
# period / READs is events a READ.  For each event, into $L/t2-r<n>/:
# <ev>-stages.txt (round 160's stages, events a READ, nfsd's CPUs 8-55
# and the rings' apart), <ev>-leaf-{nfsd,rings}.txt (leaf functions),
# <ev>-callers.txt (the top nfsd leaves' callers, two frames up) and
# <ev>-annotate-<sym>.txt for the top five nfsd leaves, to read which
# load misses and so which structure.
cd /home/serviceadmin/snitm/kernel/linux/NFSD_TCP_WRITE_ZEROCOPY/xeu-rig || exit 1
. ./common.sh
n=${1:?profile-llc.sh <n> [iodepth]}; q=${2:-96}
O=$L/t2-r$n; P=../FLAMEGRAPH/160-read-cost
declare -A PER=([llc]=20011 [l2]=50021) EVN=([llc]=ll_cache_miss_rd [l2]=l2d_cache_refill)
[ -e $O ] && { echo "t2-r$n exists"; exit 1; }
[ "$(cat /sys/kernel/kexec_crash_loaded)" = 1 ] || { echo "kdump not armed"; exit 1; }
mkdir -p $O
reads() { awk '/^proc3 /{print $9}' /proc/net/rpc/nfsd; }
(
	W=$O/run/wire-sec.tsv
	for i in $(seq 1500); do [ -f $W ] && [ $(wc -l < $W) -ge 8 ] && break; sleep 0.2; done
	pids=
	for e in llc l2; do
		perf record -q -N -a -g -e ${EVN[$e]} -c ${PER[$e]} -o /dev/shm/zc-s176-$n-$e.data -- sleep 8 > /dev/null 2>&1 & pids="$pids $!"
	done
	perf stat -a -A -x, -e cycles,ll_cache_rd,ll_cache_miss_rd,l2d_cache_refill -o $O/cache-stat.txt -- sleep 8 > /dev/null 2>&1 & pids="$pids $!"
	sleep 0.5; r0=$(reads); t0=$(date +%s.%N); sleep 8; r1=$(reads); t1=$(date +%s.%N)
	wait $pids
	echo "reads $((r1 - r0)) seconds $(echo "$t1 - $t0" | bc)" > $O/prof-window.txt
) &
./settled-iops.sh run ../FLAMEGRAPH/108-4k-randread/nfs4k.sh $n:$q; rc=$?
wait
R=$(awk '{print $2}' $O/prof-window.txt)
[ "${R:-0}" -gt 0 ] || { echo "no READs counted"; exit 1; }
awk -F, -v R=$R '$1 ~ /^CPU/ { c = substr($1, 4) + 0; g = (c >= 8 && c <= 55) ? "nfsd" : "rings"; v[g, $4] += $2 }
END { for (g = 0; g < 2; g++) { n = g ? "rings" : "nfsd"
	printf "counted (perf stat), %-5s: LLC reads %.0f, LLC read misses %.0f, L2 refills %.0f a READ\n", n, v[n, "ll_cache_rd"] / R, v[n, "ll_cache_miss_rd"] / R, v[n, "l2d_cache_refill"] / R } }' $O/cache-stat.txt | tee $O/cache-counted.txt
for e in llc l2; do
	D=/dev/shm/zc-s176-$n-$e.data; p=${PER[$e]}
	echo "=== ${EVN[$e]}, every ${p}th"
	mkdir -p $O/$e.tmp
	perf script -i $D -F comm,cpu,ip,sym 2>/dev/null > /dev/shm/zc-s176-$n-$e.txt
	# stages.awk's "us a READ" is samples x 1e6 / hz / READs: hz = 1e6 / period gives events a READ
	awk -v reads=$R -v hz=$(echo "1000000 / $p" | bc -l) -v out=$O/$e.tmp -f $P/stages.awk < /dev/shm/zc-s176-$n-$e.txt |
		sed "s/us a READ/${EVN[$e]} a READ/; s/ us / ev /g; s/ us\$/ ev/" > $O/$e-stages.txt
	cat $O/$e-stages.txt
	# leaves and their callers (two frames up), events a READ, idle left out
	awk -v reads=$R -v per=$p -v out=$O/$e '
	function grp(c) { return (c >= 8 && c <= 55) ? "nfsd" : "rings" }
	function flush(   i, idle) {
		if (!nf) return
		idle = 0
		for (i = 1; i <= nf; i++) { if (fr[i] ~ /^(el1_interrupt|el1h_64_irq|handle_softirqs|do_handle_IPI|gic_handle_irq)$/) break; if (fr[i] == "do_idle") { idle = 1; break } }
		if (!idle) { g = grp(cpu); lf[fr[1], g]++; cl[fr[1] " < " fr[2] " < " fr[3], g]++ }
		nf = 0
	}
	/^[^ \t]/ { flush(); m = match($0, /\[[0-9]+\]/); cpu = substr($0, RSTART + 1, RLENGTH - 2) + 0; next }
	/^[ \t]+[0-9a-f]+ / { s = $2; sub(/\+0x[0-9a-f]+$/, "", s); fr[++nf] = s; next }
	/^$/ { flush() }
	END { flush(); u = per / reads
		for (k in lf) { split(k, a, SUBSEP); printf "%9.2f  %s\n", lf[k] * u, a[1] > (out "-leaf-" a[2] ".unsorted") }
		for (k in cl) { split(k, a, SUBSEP); if (a[2] == "nfsd") printf "%9.2f  %s\n", cl[k] * u, a[1] > (out "-callers.unsorted") } }' < /dev/shm/zc-s176-$n-$e.txt
	for g in nfsd rings; do sort -rn $O/$e-leaf-$g.unsorted | head -60 > $O/$e-leaf-$g.txt; rm -f $O/$e-leaf-$g.unsorted; done
	sort -rn $O/$e-callers.unsorted | head -120 > $O/$e-callers.txt; rm -f $O/$e-callers.unsorted
	echo "--- leaves on nfsd's CPUs, ${EVN[$e]} a READ"; head -25 $O/$e-leaf-nfsd.txt
	echo "--- leaves on the ring CPUs"; head -12 $O/$e-leaf-rings.txt
	for s in $(head -5 $O/$e-leaf-nfsd.txt | awk '{print $2}'); do
		perf annotate -i $D --stdio -C 8-55 -s $s 2>/dev/null | grep -v '^\s*0.00 :' | head -150 > $O/$e-annotate-$s.txt
	done
	rm -rf $O/$e.tmp /dev/shm/zc-s176-$n-$e.txt
done
exit $rc
