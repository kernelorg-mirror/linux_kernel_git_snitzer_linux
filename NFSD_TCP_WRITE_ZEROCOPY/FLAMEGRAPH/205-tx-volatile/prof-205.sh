#!/bin/bash
# prof-205.sh: FLAMEGRAPH round 205, the move at the fill (cb7329636bedb)
# profiled at N and Y (Mike, 27 November: "Running with Y and doing
# profile to see what may have slowed, or exposed new bottleneck due to
# memory no longer commanding time?").  On sunrpc AEE2 (built from the
# same source, /var/tmp/zc-run-logs/sunrpc-205-drain), READ passes in
# turns, N (t2-r1799, r1801) and Y (t2-r1800, r1802), each read-check.sh
# at RUNTIME=55 as round 201's t2-r1741, with:
#   from the load's 25th second, 8 s: perf record -a -g of cycles, charged
#     to stages a READ by round 160's stages.awk (nfsd's CPUs 8-55, the
#     rings 0-7 and 56-63), with flame graphs; and beside it perf stat of
#     cycles, instructions, stall_backend, stall_backend_mem, l3d and
#     last-level refills on nfsd's CPUs and on the rings' (cpu.txt);
#   from its 36th second, 8 s: the mesh (mesh.txt): memory requests, the
#     system cache's misses, fills, evictions, address hazards, retries,
#     snoops, dirty interventions, its queues' occupancy and data stalls,
#     and the PCIe nodes' read and write beats.
# Then build 552's own sunrpc (85CE) back.  svc_reply_tx_volatile through
# step.sh before each pass's mount, N after each and on exit.
set -u
X=/home/serviceadmin/snitm/kernel/linux/NFSD_TCP_WRITE_ZEROCOPY/xeu-rig; cd "$X" || exit 1
. ./common.sh > /dev/null 2>&1
FG=${FG:-/opt/FlameGraph}
ST=$(cd ../FLAMEGRAPH/160-read-cost && pwd)/stages.awk
SP=/sys/module/sunrpc/parameters
LD=$L/prof-205; mkdir -p $LD
NEW=AEE21D4BDA36367A876E903 OLD=85CEBC69F9D9B2FC91634A0
U=/lib/modules/$(uname -r)/updates
say() { echo "$(date +%T) $*"; }
for n in 1799 1800 1801 1802; do [ -e $L/t2-r$n ] && { say "t2-r$n exists"; exit 1; }; done
[ "$(cat /sys/kernel/kexec_crash_loaded)" = 1 ] || { say "kdump not armed"; exit 1; }
[ "$(ss -Htn state established '( sport = :2049 )' | wc -l)" = 0 ] || { say "a client is connected"; exit 1; }
[ "$(cat /sys/module/sunrpc/srcversion)" = $OLD ] || { say "sunrpc is not $OLD"; exit 1; }
[ "$(modinfo -F srcversion $L/sunrpc-205-drain/sunrpc/sunrpc.ko)" = $NEW ] || { say "the built sunrpc is not $NEW"; exit 1; }
./settled.sh audit rest 2>&1 | tail -1 | grep -q 'the settled setting' || { say "not settled"; exit 1; }
trap 'echo N > $SP/svc_reply_tx_volatile 2>/dev/null; say "on exit: sunrpc $(cat /sys/module/sunrpc/srcversion), svc_reply_tx_volatile $(cat $SP/svc_reply_tx_volatile), $(./settled.sh audit rest 2>&1 | tail -1)"' EXIT

up() {	# both ports, the settled setting
	./settled.sh apply 2>&1 | tail -1 | grep -q 'the settled setting' || { say "not settled after the swap"; exit 1; }
	for d in 192.168.1.106 192.168.0.106; do ping -c3 -W2 $d > /dev/null || { say "$d does not answer"; exit 1; }; done
}
say "swap: sunrpc $NEW into updates/"
./step.sh $LD swap-$NEW ./swap-sunrpc.sh $L/sunrpc-205-drain || { say "swap failed"; exit 1; }
[ "$(cat /sys/module/sunrpc/srcversion)" = $NEW ] || { say "sunrpc is not $NEW"; exit 1; }
up; say "sunrpc $(cat /sys/module/sunrpc/srcversion), the settled setting, both ports answer"

at() { for i in $(seq 3000); do [ -f $L/t2-r$1/run/wire-sec.tsv ] && [ $(wc -l < $L/t2-r$1/run/wire-sec.tsv) -ge $2 ] && return 0; sleep 0.2; done; return 1; }
reads() { awk '/^proc3 /{print $9}' /proc/net/rpc/nfsd; }
CE=cycles,instructions,stall_backend,stall_backend_mem,l3d_cache_refill,ll_cache_miss_rd
ME=arm_cmn/hnf_mc_reqs/,arm_cmn/hnf_cache_miss/,arm_cmn/hnf_cache_fill/,arm_cmn/hnf_slc_eviction/
ME=$ME,arm_cmn/hnf_pocq_addrhaz/,arm_cmn/hnf_pocq_class_retry_class0/,arm_cmn/hnf_snp_sent/,arm_cmn/hnf_intv_dirty/,arm_cmn/hnf_snp_fwded/
ME=$ME,arm_cmn/hnf_qos_pocq_occupancy_write/,arm_cmn/hnf_qos_pocq_occupancy_read/,arm_cmn/hnf_txdat_stall/
for s in 0 1 2; do ME=$ME,arm_cmn/rnid_s${s}_rdata_beats/,arm_cmn/rnid_s${s}_wdata_beats/; done

for r in 1799:N 1800:Y 1801:N 1802:Y; do
	IFS=: read -r n v <<< "$r"
	O=$L/t2-r$n PD=/dev/shm/zc-p205-$n.data
	[ "$(ss -Htn state established '( sport = :2049 )' | wc -l)" = 0 ] || { say "a client is connected"; exit 1; }
	./step.sh $LD vol-$n-$v sh -c "echo $v > $SP/svc_reply_tx_volatile" || exit 1
	say "t2-r$n $v: READ pass, profiled from 25 s, the mesh from 36 s"
	mkdir -p $O
	(
		at $n 25 || exit 0
		perf record -q -N -a -g -e cycles -F 999 -o $PD -- sleep 8 > /dev/null 2>&1 & ppid=$!
		perf stat -x, -C 8-55 -e $CE -o $O/cpu-nfsd.txt -- sleep 8 > /dev/null 2>&1 & s1=$!
		perf stat -x, -C 0-7,56-63 -e $CE -o $O/cpu-rings.txt -- sleep 8 > /dev/null 2>&1 & s2=$!
		sleep 0.5; r0=$(reads); t0=$(date +%s.%N); sleep 8; r1=$(reads); t1=$(date +%s.%N)
		wait $ppid $s1 $s2
		echo "reads $((r1 - r0)) seconds $(echo "$t1 - $t0" | bc)" > $O/prof-window.txt
		at $n 36 || exit 0
		perf stat -a -x, -e $ME -o $O/mesh.txt -- sleep 8 > /dev/null 2>&1
	) &
	bg=$!
	RUNTIME=55 ./read-check.sh $n > $L/prof-205-$n.out 2>&1
	wait $bg
	./step.sh $LD vol-$n-N sh -c "echo N > $SP/svc_reply_tx_volatile"
	say "t2-r$n $v: $(grep 'check:' $L/prof-205-$n.out | sed 's/.*check: //')"
	say "t2-r$n $v: $(cat $O/prof-window.txt) | $(grep -E '^server CPUs busy' $O/run/summary.txt)"
	R=$(awk '{print $2}' $O/prof-window.txt)
	perf script --kallsyms=/proc/kallsyms -i $PD -F comm,cpu,ip,sym 2>/dev/null |
		awk -v reads=$R -v hz=999 -v out=$O -f $ST > $O/stages.txt
	rm -f $PD
	for g in nfsd rings; do
		[ -s $O/$g.folded ] && $FG/flamegraph.pl --title "t2-r$n $g CPUs, READ at $v" $O/$g.folded > $O/$g.svg 2>/dev/null
	done
	for g in nfsd rings; do
		awk -F, -v g=$g '{v[$3] = $1} END {c = v["cycles"]; if (!c) exit;
			printf "%s CPUs: IPC %.2f, stall_backend %.1f%%, of it memory %.1f%% of cycles, l3d refills %.1f M/s, LL read misses %.1f M/s\n",
			g, v["instructions"] / c, 100 * v["stall_backend"] / c, 100 * v["stall_backend_mem"] / c, v["l3d_cache_refill"] / 8e6, v["ll_cache_miss_rd"] / 8e6}' $O/cpu-$g.txt
	done | sed "s/^/$(date +%T) t2-r$n $v: /"
	awk -F, '$3 ~ /arm_cmn/ {e = $3; gsub(/arm_cmn\/|\//, "", e); printf "%s %.1f M/s; ", e, $1 / 8e6} END {print ""}' $O/mesh.txt |
		sed "s/^/$(date +%T) t2-r$n $v: mesh /"
done

say "swap: build 552's own sunrpc back"
./step.sh $LD unswap-rm rm -f $U/sunrpc.ko
./step.sh $LD unswap-depmod depmod -a
SUNRPC_KO=none ./step.sh $LD unswap ./swap-sunrpc.sh || { say "swap back failed"; exit 1; }
[ "$(cat /sys/module/sunrpc/srcversion)" = $OLD ] || { say "sunrpc is not $OLD"; exit 1; }
up; say "sunrpc $(cat /sys/module/sunrpc/srcversion), updates/ $(ls -A $U | wc -l) files, the settled setting, both ports answer"
n=$(dmesg | sed -n '/zc-step vol-1799-N: start/,$p' | grep -cE 'WARNING:|BUG:|Oops')
say "kernel warnings since the first pass: $n"
say "prof-205 all done"
