#!/bin/bash
# sweep-205.sh: FLAMEGRAPH round 205 (Mike, 28 November: "run both, the
# age sweep and perf c2c").  On sunrpc 7FD5 (the tip, cb596d909ac7d: the
# move at the fill with svc_reply_tx_min_age_us, the sweep's switch;
# /var/tmp/zc-run-logs/sunrpc-205-age), framed READ passes (frame.sh),
# each with take-age.bt from the load's 28th second for 5 s and the mesh
# from its 36th for 8 s:
#   t2-r1803  N
#   t2-r1804  Y, min age 0       (as AEE2)
#   t2-r1805  Y, min age 150 us
#   t2-r1806  Y, min age 300 us
#   t2-r1807  Y, min age 600 us
#   t2-r1808  N again (drift)
# If the system cache's data path is what slows the drives, its stalls
# and the drives' reads in flight fall as the age rises, while memory a
# byte sent rises.  perf c2c needs SPE, which tardis2's firmware does
# not expose (arm_spe_pmu loads and registers nothing), so then, in its
# place, where skb_splice_from_iter() spends its cycles, by instruction:
#   t2-r1809  N, perf record of cycles from the 25th second for 8 s
#   t2-r1810  Y, min age 0, the same
# its samples by offset beside the function's code from /proc/kcore.
# Then build 552's own sunrpc (85CE) back.
set -u
X=/home/serviceadmin/snitm/kernel/linux/NFSD_TCP_WRITE_ZEROCOPY/xeu-rig; cd "$X" || exit 1
. ./common.sh > /dev/null 2>&1
H=$(cd ../FLAMEGRAPH/205-tx-volatile && pwd)
SP=/sys/module/sunrpc/parameters
LD=$L/sweep-205; mkdir -p $LD
NEW=7FD563CA72514969E583F6C OLD=85CEBC69F9D9B2FC91634A0
U=/lib/modules/$(uname -r)/updates
say() { echo "$(date +%T) $*"; }
for n in $(seq 1803 1810); do [ -e $L/t2-r$n ] && { say "t2-r$n exists"; exit 1; }; done
[ "$(cat /sys/kernel/kexec_crash_loaded)" = 1 ] || { say "kdump not armed"; exit 1; }
[ "$(ss -Htn state established '( sport = :2049 )' | wc -l)" = 0 ] || { say "a client is connected"; exit 1; }
[ "$(cat /sys/module/sunrpc/srcversion)" = $OLD ] || { say "sunrpc is not $OLD"; exit 1; }
[ "$(modinfo -F srcversion $L/sunrpc-205-age/sunrpc/sunrpc.ko)" = $NEW ] || { say "the built sunrpc is not $NEW"; exit 1; }
./settled.sh audit rest 2>&1 | tail -1 | grep -q 'the settled setting' || { say "not settled"; exit 1; }
trap 'echo N > $SP/svc_reply_tx_volatile 2>/dev/null; echo 0 > $SP/svc_reply_tx_min_age_us 2>/dev/null; say "on exit: sunrpc $(cat /sys/module/sunrpc/srcversion), $(./settled.sh audit rest 2>&1 | tail -1)"' EXIT
up() {
	./settled.sh apply 2>&1 | tail -1 | grep -q 'the settled setting' || { say "not settled after the swap"; exit 1; }
	for d in 192.168.1.106 192.168.0.106; do ping -c3 -W2 $d > /dev/null || { say "$d does not answer"; exit 1; }; done
}
say "swap: sunrpc $NEW into updates/"
./step.sh $LD swap-$NEW ./swap-sunrpc.sh $L/sunrpc-205-age || { say "swap failed"; exit 1; }
[ "$(cat /sys/module/sunrpc/srcversion)" = $NEW ] || { say "sunrpc is not $NEW"; exit 1; }
up; say "sunrpc $(cat /sys/module/sunrpc/srcversion), the settled setting, both ports answer"

at() { for i in $(seq 3000); do [ -f $L/t2-r$1/run/wire-sec.tsv ] && [ $(wc -l < $L/t2-r$1/run/wire-sec.tsv) -ge $2 ] && return 0; sleep 0.2; done; return 1; }
ME=arm_cmn/dtc_cycles/,arm_cmn/hnf_mc_reqs/,arm_cmn/hnf_cache_miss/,arm_cmn/hnf_slc_eviction/
ME=$ME,arm_cmn/hnf_txdat_stall/,arm_cmn/hnf_txrsp_stall/,arm_cmn/hnf_pocq_addrhaz/
ME=$ME,arm_cmn/rnid_s0_rdata_beats/,arm_cmn/rnid_s0_wdata_beats/
set_pass() {	# n vol age
	./step.sh $LD age-$1-$3 sh -c "echo $3 > $SP/svc_reply_tx_min_age_us" || exit 1
	./step.sh $LD vol-$1-$2 sh -c "echo $2 > $SP/svc_reply_tx_volatile" || exit 1
}
for r in 1803:N:0 1804:Y:0 1805:Y:150 1806:Y:300 1807:Y:600 1808:N:0; do
	IFS=: read -r n v a <<< "$r"
	O=$L/t2-r$n
	[ "$(ss -Htn state established '( sport = :2049 )' | wc -l)" = 0 ] || { say "a client is connected"; exit 1; }
	set_pass $n $v $a
	say "t2-r$n $v min age $a us: READ pass"
	(
		at $n 28 || exit 0
		bpftrace -e "$(cat $H/take-age.bt) interval:s:5 { exit(); }" > $O/take-age.txt 2>&1
		at $n 36 || exit 0
		perf stat -a -x, -e $ME -o $O/mesh.txt -- sleep 8 > /dev/null 2>&1
	) &
	bg=$!
	../FLAMEGRAPH/186-read-pass-profile/frame.sh $n > $L/sweep-205-$n.out 2>&1
	wait $bg
	./step.sh $LD vol-$n-N sh -c "echo N > $SP/svc_reply_tx_volatile"
	say "t2-r$n $v $a: $(grep 'check:' $L/sweep-205-$n.out | sed 's/.*check: //')"
	say "t2-r$n $v $a: $(grep ' DMA ' $L/sweep-205-$n.out | sed 's/^t2-r[0-9]*: //')"
	awk '/^@done_to_take_sum:/ {s = $2} /^@done_to_take_n:/ {c = $2} END {if (c) printf "age at the take %.0f us mean over %d pages; ", s / c, c}' $O/take-age.txt > $O/age.txt
	awk '/^@done_to_take_us:/ {h = 1; next} h && /^\[/ {l = $0; sub(/ *\|.*/, "", l); split(l, a, /[][,) ]+/); n = a[length(a)]; t += n; b[++k] = a[2]; c[k] = n} h && /^$/ {h = 0}
		END {for (i = 1; i <= k; i++) {s += c[i]; if (s >= t / 2) {printf "median from %s us", b[i]; exit}}}' $O/take-age.txt >> $O/age.txt
	say "t2-r$n $v $a: $(cat $O/age.txt) | $(cat $SP/svc_reply_tx_volatile_stats)"
	awk -F, '$3 ~ /arm_cmn/ {e = $3; gsub(/arm_cmn\/|\//, "", e); v[e] = $1}
		END {c = v["dtc_cycles"]; printf "mesh: memory requests %.0f M/s, cache misses %.0f, evictions %.0f, data stalls %.0f M/s (%.1f%% of 32 HN-F cycles), response stalls %.0f, address hazards %.1f, PCIe beats r/w %.0f / %.0f",
			v["hnf_mc_reqs"] / 8e6, v["hnf_cache_miss"] / 8e6, v["hnf_slc_eviction"] / 8e6, v["hnf_txdat_stall"] / 8e6, c ? 100 * v["hnf_txdat_stall"] / (32 * c) : 0,
			v["hnf_txrsp_stall"] / 8e6, v["hnf_pocq_addrhaz"] / 8e6, v["rnid_s0_rdata_beats"] / 8e6, v["rnid_s0_wdata_beats"] / 8e6}' $O/mesh.txt |
		sed "s/^/$(date +%T) t2-r$n $v $a: /"; echo
done

for r in 1809:N 1810:Y; do
	IFS=: read -r n v <<< "$r"
	O=$L/t2-r$n PD=/dev/shm/zc-s205-$n.data
	[ "$(ss -Htn state established '( sport = :2049 )' | wc -l)" = 0 ] || { say "a client is connected"; exit 1; }
	set_pass $n $v 0
	say "t2-r$n $v: READ pass, cycles from 25 s for skb_splice_from_iter()"
	mkdir -p $O
	( at $n 25 && perf record -q -N -a -e cycles -F 2999 -o $PD -- sleep 8 > /dev/null 2>&1 ) &
	bg=$!
	./read-check.sh $n > $L/sweep-205-$n.out 2>&1
	wait $bg
	./step.sh $LD vol-$n-N sh -c "echo N > $SP/svc_reply_tx_volatile"
	say "t2-r$n $v: $(grep 'check:' $L/sweep-205-$n.out | sed 's/.*check: //')"
	perf script --kallsyms=/proc/kallsyms -i $PD -F sym,symoff 2>/dev/null | awk '$1 ~ /^skb_splice_from_iter\+/ {sub(/^skb_splice_from_iter\+/, "", $1); c[$1]++; t++}
		END {for (o in c) printf "%s %d %.1f%%\n", o, c[o], 100 * c[o] / t}' | sort -k2 -n -r > $O/splice-offsets.txt
	perf script --kallsyms=/proc/kallsyms -i $PD -F sym 2>/dev/null | awk '{t++} $1 == "skb_splice_from_iter" {s++} END {printf "skb_splice_from_iter %d of %d samples (%.2f%%)\n", s, t, 100 * s / t}' > $O/splice-share.txt
	rm -f $PD
	say "t2-r$n $v: $(cat $O/splice-share.txt); hottest offsets: $(head -6 $O/splice-offsets.txt | tr '\n' ';')"
done
a=$(awk '$3 == "skb_splice_from_iter" {print $1}' /proc/kallsyms | head -1)
e=$(awk -v a=$a 'f {print $1; exit} $1 == a {f = 1}' <(sort /proc/kallsyms | awk '$2 ~ /[tT]/'))
objdump -d --start-address=0x$a --stop-address=0x$e /proc/kcore > $LD/skb_splice_from_iter.dis 2>&1
say "skb_splice_from_iter at 0x$a to 0x$e: $(grep -c '^ *[0-9a-f]*:' $LD/skb_splice_from_iter.dis) instructions in $LD/skb_splice_from_iter.dis"

say "swap: build 552's own sunrpc back"
./step.sh $LD unswap-rm rm -f $U/sunrpc.ko
./step.sh $LD unswap-depmod depmod -a
SUNRPC_KO=none ./step.sh $LD unswap ./swap-sunrpc.sh || { say "swap back failed"; exit 1; }
[ "$(cat /sys/module/sunrpc/srcversion)" = $OLD ] || { say "sunrpc is not $OLD"; exit 1; }
up; say "sunrpc $(cat /sys/module/sunrpc/srcversion), updates/ $(ls -A $U | wc -l) files, the settled setting, both ports answer"
n=$(dmesg | sed -n '/zc-step age-1803-0: start/,$p' | grep -cE 'WARNING:|BUG:|Oops')
say "kernel warnings since the first pass: $n"
say "sweep-205 all done"
