#!/bin/bash
# perhnf-205.sh: FLAMEGRAPH round 205 (Mike, 28 November: "add the
# per-HN-F stall counts after the splice passes").  Whether the system
# cache's data stalls at Y (hnf_txdat_stall, 8.9% of the 64 home nodes'
# cycles at N, 9.9% at Y with a least age of 0) are every home node's or
# a few hot ones'.  The first run found 64 HN-Fs, not 32: each HN-F
# position on the map has two.  Each pass also records cycles from the
# load's 25th second for 8 s, for skb_splice_from_iter() by instruction
# at N and Y (sweep-205.sh's own read printed no symbols: perf script
# prints sym only with ip).  Waits for sweep-205.sh's own "all done" line, then:
#   probe     the 32 HN-Fs' node IDs: with bynodeid=1 the arm_cmn driver
#             opens an hnf_ event only on an HN-F's ID (0 to 0xfff tried,
#             on the idle host)
#   swap      sunrpc 7FD5 (cb596d909ac7d) into updates/
#   t2-r1811  N, a framed READ pass, hnf_txdat_stall on each HN-F and the
#             mesh's cycles for 8 s from the load's 36th second
#   t2-r1812  Y with a least age of 0, the same
#   swap      build 552's own sunrpc (85CE) back
set -u
X=/home/serviceadmin/snitm/kernel/linux/NFSD_TCP_WRITE_ZEROCOPY/xeu-rig; cd "$X" || exit 1
. ./common.sh > /dev/null 2>&1
SP=/sys/module/sunrpc/parameters
LD=$L/perhnf-205; mkdir -p $LD
NEW=7FD563CA72514969E583F6C OLD=85CEBC69F9D9B2FC91634A0
U=/lib/modules/$(uname -r)/updates
say() { echo "$(date +%T) $*"; }
until grep -q 'sweep-205 all done' $L/sweep-205.log; do sleep 10; done
say "sweep-205 is done"
for n in 1811 1812; do [ -e $L/t2-r$n ] && { say "t2-r$n exists"; exit 1; }; done
[ "$(ss -Htn state established '( sport = :2049 )' | wc -l)" = 0 ] || { say "a client is connected"; exit 1; }
[ "$(cat /sys/module/sunrpc/srcversion)" = $OLD ] || { say "sunrpc is not $OLD"; exit 1; }
trap 'echo N > $SP/svc_reply_tx_volatile 2>/dev/null; echo 0 > $SP/svc_reply_tx_min_age_us 2>/dev/null; say "on exit: sunrpc $(cat /sys/module/sunrpc/srcversion), $(./settled.sh audit rest 2>&1 | tail -1)"' EXIT

: > $LD/hnf-ids.txt
for i in $(seq 0 4095); do
	perf stat -a -x, -e arm_cmn/hnf_txdat_stall,bynodeid=1,nodeid=$i/ -- true > /dev/null 2>&1 && printf '0x%x\n' $i >> $LD/hnf-ids.txt
done
say "HN-F node IDs: $(wc -l < $LD/hnf-ids.txt): $(tr '\n' ' ' < $LD/hnf-ids.txt)"
[ "$(wc -l < $LD/hnf-ids.txt)" = 64 ] || { say "not 64 HN-Fs: stopping"; exit 1; }
E=arm_cmn/dtc_cycles/
for id in $(cat $LD/hnf-ids.txt); do E=$E,arm_cmn/hnf_txdat_stall,bynodeid=1,nodeid=$id/; done

up() {
	./settled.sh apply 2>&1 | tail -1 | grep -q 'the settled setting' || { say "not settled after the swap"; exit 1; }
	for d in 192.168.1.106 192.168.0.106; do ping -c3 -W2 $d > /dev/null || { say "$d does not answer"; exit 1; }; done
}
say "swap: sunrpc $NEW into updates/"
./step.sh $LD swap-$NEW ./swap-sunrpc.sh $L/sunrpc-205-age || { say "swap failed"; exit 1; }
[ "$(cat /sys/module/sunrpc/srcversion)" = $NEW ] || { say "sunrpc is not $NEW"; exit 1; }
up; say "sunrpc $(cat /sys/module/sunrpc/srcversion), the settled setting, both ports answer"

at() { for i in $(seq 3000); do [ -f $L/t2-r$1/run/wire-sec.tsv ] && [ $(wc -l < $L/t2-r$1/run/wire-sec.tsv) -ge $2 ] && return 0; sleep 0.2; done; return 1; }
for r in 1811:N 1812:Y; do
	IFS=: read -r n v <<< "$r"
	O=$L/t2-r$n
	[ "$(ss -Htn state established '( sport = :2049 )' | wc -l)" = 0 ] || { say "a client is connected"; exit 1; }
	./step.sh $LD age-$n-0 sh -c "echo 0 > $SP/svc_reply_tx_min_age_us" || exit 1
	./step.sh $LD vol-$n-$v sh -c "echo $v > $SP/svc_reply_tx_volatile" || exit 1
	say "t2-r$n $v: READ pass, hnf_txdat_stall by HN-F from 36 s"
	PD=/dev/shm/zc-h205-$n.data
	( at $n 25 && perf record -q -N -a -e cycles -F 2999 -o $PD -- sleep 8 > /dev/null 2>&1
	  at $n 36 && perf stat -a -x, -e $E -o $O/perhnf.txt -- sleep 8 > /dev/null 2>&1 ) &
	bg=$!
	../FLAMEGRAPH/186-read-pass-profile/frame.sh $n > $L/perhnf-205-$n.out 2>&1
	wait $bg
	./step.sh $LD vol-$n-N sh -c "echo N > $SP/svc_reply_tx_volatile"
	say "t2-r$n $v: $(grep 'check:' $L/perhnf-205-$n.out | sed 's/.*check: //')"
	say "t2-r$n $v: $(grep ' DMA ' $L/perhnf-205-$n.out | sed 's/^t2-r[0-9]*: //')"
	perf script --kallsyms=/proc/kallsyms -i $PD -F ip,sym,symoff 2>/dev/null > $O/samples.txt
	rm -f $PD
	awk '{t++} $2 ~ /^skb_splice_from_iter\+/ {s++; o = $2; sub(/^skb_splice_from_iter\+/, "", o); c[o]++}
		END {printf "skb_splice_from_iter %d of %d samples (%.2f%%), at +0x150 (the ldrb of page_type, the line of _refcount) %d (%.1f%% of it)\n", s, t, 100 * s / t, c["0x150"], s ? 100 * c["0x150"] / s : 0}' $O/samples.txt > $O/splice.txt
	gzip -f $O/samples.txt
	say "t2-r$n $v: $(cat $O/splice.txt)"
	# The event's own name has commas (",bynodeid=1,nodeid=0x88"): the
	# node is taken from the line, the percentage counted from the end.
	awk -F, '/dtc_cycles/ {c = $1} /nodeid=/ {match($0, /nodeid=0x[0-9a-f]+/); id = substr($0, RSTART + 7, RLENGTH - 7); n = split($0, f, ","); s[id] = $1; p[id] = f[n - 2]}
		END {for (id in s) printf "%s %.2f %s\n", id, 100 * s[id] / c, p[id]}' $O/perhnf.txt | sort -k2 -g -r > $O/perhnf-pct.txt
	say "t2-r$n $v: per HN-F, % of cycles stalled (node, %, % of the time counted), most first: $(tr '\n' ';' < $O/perhnf-pct.txt)"
	awk '{s += $2; q += $2 * $2; n++; if (!mn || $2 < mn) mn = $2; if ($2 > mx) mx = $2}
		END {m = s / n; printf "mean %.1f%%, sd %.1f, min %.1f, max %.1f over %d HN-Fs\n", m, sqrt(q / n - m * m), mn, mx, n}' $O/perhnf-pct.txt |
		sed "s/^/$(date +%T) t2-r$n $v: /"
done

say "swap: build 552's own sunrpc back"
./step.sh $LD unswap-rm rm -f $U/sunrpc.ko
./step.sh $LD unswap-depmod depmod -a
SUNRPC_KO=none ./step.sh $LD unswap ./swap-sunrpc.sh || { say "swap back failed"; exit 1; }
[ "$(cat /sys/module/sunrpc/srcversion)" = $OLD ] || { say "sunrpc is not $OLD"; exit 1; }
up; say "sunrpc $(cat /sys/module/sunrpc/srcversion), updates/ $(ls -A $U | wc -l) files, the settled setting, both ports answer"
say "perhnf-205 all done"
