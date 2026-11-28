#!/bin/bash
# ri3-205.sh: FLAMEGRAPH round 205 (Mike, 28 November: "yes, queue all
# three after the current run finishes").  ri2-205.sh's READ passes with
# RI read 74.9 to 75.4 GB/s against 80.1 to 80.9 without, at a quarter
# of the memory: where does RI's cost lie?  After ri2-205.sh, an xeu
# with one more switch is built (tx_ri_dry: the buffer descriptors cut
# as for RI, the bit not set; Patch18 on kmod-xsight-16k-ri's), then on
# sunrpc 9812 and that xeu:
#   t2-r1838  C (tx_volatile, discard and tx_ri Y) with every
#             crosspoint's data flits sent and stalled by direction from
#             the load's 12th second for 20 s, as t2-r1813 without RI
#   t2-r1839  S: C with tx_ri_dry Y, the cut alone; the mesh's counters
#   t2-r1840  B: tx_volatile Y alone, beside it; the mesh's counters
#   t2-r1841  A (tx_volatile N) with round 201's d2c.bt: each drive
#             command's time
#   t2-r1842  C with d2c.bt
# then build 552's own sunrpc (85CE) and xeu (4FE2) back.  No loss is
# forced, as ri2-205.sh.
set -u
X=/home/serviceadmin/snitm/kernel/linux/NFSD_TCP_WRITE_ZEROCOPY/xeu-rig; cd "$X" || exit 1
. ./common.sh > /dev/null 2>&1
H=$(cd ../FLAMEGRAPH/205-tx-volatile && pwd)
LD=$L/ri3-205; mkdir -p $LD
XOLD=4FE2E7FF217385CDB5D4BB2
SNEW=9812D2ADB36F7C79896A37C SOLD=85CEBC69F9D9B2FC91634A0
U=/lib/modules/$(uname -r)/updates
SP=/sys/module/sunrpc/parameters XP=/sys/module/xeu/parameters
export EXP_XEU_RELEASE=17
say() { echo "$(date +%T) $*"; }
idle() { [ "$(ss -Htn state established '( sport = :2049 )' | wc -l)" = 0 ]; }
pings() { local r=0; for d in 192.168.1.106 192.168.0.106; do ping -c3 -W2 $d > /dev/null || { say "$d does not answer"; r=1; }; done; return $r; }
settled() { ./settled.sh apply 2>&1 | tail -1 | grep -v BAD | grep -q 'the settled setting'; }
mesh() {	# mesh <n> <tag>
	awk -F, '$3 ~ /arm_cmn/ {e = $3; gsub(/arm_cmn\/|\//, "", e); v[e] = $1}
		END {c = v["dtc_cycles"]; printf "mesh: memory requests %.0f M/s, cache misses %.0f, evictions %.0f, data stalls %.1f%% of 64 HN-F cycles, address hazards %.1f, PCIe beats r/w %.0f / %.0f\n",
			v["hnf_mc_reqs"] / 8e6, v["hnf_cache_miss"] / 8e6, v["hnf_slc_eviction"] / 8e6, c ? 100 * v["hnf_txdat_stall"] / (64 * c) : 0,
			v["hnf_pocq_addrhaz"] / 8e6, v["rnid_s0_rdata_beats"] / 8e6, v["rnid_s0_wdata_beats"] / 8e6}' $L/t2-r$1/mesh.txt |
		sed "s/^/$(date +%T) t2-r$1 $2: /"
}
for n in $(seq 1838 1842); do [ -e $L/t2-r$n ] && { say "t2-r$n exists"; exit 1; }; done
until grep -q 'ri2-205 all done' $L/ri2-205.log; do sleep 10; done
say "ri2-205 is done"
idle || { say "a client is connected"; exit 1; }
[ "$(cat /sys/module/xeu/srcversion)" = $XOLD ] && [ "$(cat /sys/module/sunrpc/srcversion)" = $SOLD ] || { say "not build 552's own modules"; exit 1; }
RPMTREE=$L/rpmtree-rci T=$L/kmod-xsight-16k-ridry ./build-kmod.sh > $LD/build-kmod.out 2>&1 || { say "the xeu build failed: $(tail -3 $LD/build-kmod.out)"; exit 1; }
rm -rf $L/kmod-xsight-16k-ridry/BUILD
XKO=$(find $L/kmod-xsight-16k-ridry/x -name xeu.ko)
XNEW=$(modinfo -F srcversion $XKO)
modinfo $XKO | grep -q 'parm: *tx_ri_dry' || { say "the built xeu has no tx_ri_dry"; exit 1; }
say "built xeu $XNEW with tx_ri_dry"
[ "$(modinfo -F srcversion $L/sunrpc-205-ri/sunrpc/sunrpc.ko)" = $SNEW ] || { say "the built sunrpc is not $SNEW"; exit 1; }

reload() {	# reload <tag>: xeu as modprobe finds it, both ports set up again
	idle || { say "NFS connections are up: no reload"; return 1; }
	./step.sh $LD xeu-rmmod-$1 rmmod xeu || { say "rmmod xeu failed"; return 1; }
	./step.sh $LD xeu-modprobe-$1 modprobe xeu || { say "modprobe xeu failed"; return 1; }
	sleep 10
	./step.sh $LD port-a-$1 ./port-setup.sh enp161s0f0 0 > /dev/null || { say "port a's setup failed"; return 1; }
	./step.sh $LD port-b-$1 ./port-setup.sh enp164s0f0 56 > /dev/null || { say "port b's setup failed"; return 1; }
	say "xeu $(cat /sys/module/xeu/srcversion); $(./settled.sh apply 2>&1 | tail -1)"
	pings || { say "a port is dead after the reload"; return 1; }
	say "both ports answer"
}
off() {
	for f in $XP/tx_ri_dry $XP/tx_ri $XP/tx_rci $SP/svc_reply_tx_discard $SP/svc_reply_tx_volatile; do [ -e $f ] && echo N > $f; done
	[ -e $SP/svc_reply_tx_min_age_us ] && echo 0 > $SP/svc_reply_tx_min_age_us
}
BACK=0
back() {
	[ $BACK = 1 ] && return; BACK=1
	say "back: build 552's own sunrpc and xeu"
	off
	until idle; do sleep 2; done
	if [ "$(cat /sys/module/sunrpc/srcversion)" != $SOLD ]; then
		./step.sh $LD s-un-rm rm -f $U/sunrpc.ko
		./step.sh $LD s-un-depmod depmod -a
		SUNRPC_KO=none ./step.sh $LD s-unswap ./swap-sunrpc.sh || say "sunrpc's swap back failed"
	fi
	if [ "$(cat /sys/module/xeu/srcversion)" != $XOLD ]; then
		./step.sh $LD x-un-rm rm -f $U/xeu.ko
		./step.sh $LD x-un-depmod depmod -a
		reload stock
	fi
	unset EXP_XEU_RELEASE
	say "sunrpc $(cat /sys/module/sunrpc/srcversion), xeu $(cat /sys/module/xeu/srcversion), updates/ $(ls -A $U | wc -l) files; $(./settled.sh apply 2>&1 | tail -1)"
	pings && say "both ports answer"
	say "kernel warnings since the swap: $(dmesg | sed -n '/zc-step s-swap: start/,$p' | grep -cE 'WARNING:|BUG:|Oops')"
	say "ri3-205 all done"
}
trap back EXIT

[ "$(cat /sys/kernel/kexec_crash_loaded)" = 1 ] || { say "kdump not armed"; exit 1; }
[ -e $XP/tx_rci ] && echo N > $XP/tx_rci
say "swap: sunrpc $SNEW into updates/"
./step.sh $LD s-swap ./swap-sunrpc.sh $L/sunrpc-205-ri || { say "sunrpc's swap failed"; exit 1; }
[ "$(cat /sys/module/sunrpc/srcversion)" = $SNEW ] && [ -e $SP/svc_reply_tx_discard ] || { say "sunrpc $SNEW is not loaded"; exit 1; }
say "swap: xeu $XNEW into updates/"
./step.sh $LD x-cp cp $XKO $U/xeu.ko || exit 1
./step.sh $LD x-depmod depmod -a || exit 1
[ "$(modinfo -F srcversion xeu)" = $XNEW ] || { say "modprobe would not load $XNEW"; exit 1; }
reload ri || exit 1
[ "$(cat /sys/module/xeu/srcversion)" = $XNEW ] && [ -e $XP/tx_ri ] || { say "xeu $XNEW is not loaded"; exit 1; }
settled || { say "not settled: $(./settled.sh apply 2>&1 | tail -1)"; exit 1; }

at() { for i in $(seq 3000); do [ -f $L/t2-r$1/run/wire-sec.tsv ] && [ $(wc -l < $L/t2-r$1/run/wire-sec.tsv) -ge $2 ] && return 0; sleep 0.2; done; return 1; }
ME=arm_cmn/dtc_cycles/,arm_cmn/hnf_mc_reqs/,arm_cmn/hnf_cache_miss/,arm_cmn/hnf_slc_eviction/
ME=$ME,arm_cmn/hnf_txdat_stall/,arm_cmn/hnf_txrsp_stall/,arm_cmn/hnf_pocq_addrhaz/
ME=$ME,arm_cmn/rnid_s0_rdata_beats/,arm_cmn/rnid_s0_wdata_beats/
LE=arm_cmn/dtc_cycles/
for y in 0 1 2 3 4 5; do for x in 0 1 2 3 4 5 6 7 8 9; do
	id=$(printf 0x%x $(( (x << 7) | (y << 3) )))
	for d in n s e w p0 p1; do for k in valid stall; do
		LE=$LE,arm_cmn/mxp_${d}_dat_txflit_$k,bynodeid=1,nodeid=$id/
	done; done
done; done
D2C=$(cd ../FLAMEGRAPH/201-tsq-128k && pwd)/d2c.bt
arm() {	# arm <n> <volatile> <discard and tx_ri> <dry>
	./step.sh $LD p-$1-age sh -c "echo 0 > $SP/svc_reply_tx_min_age_us" || exit 1
	./step.sh $LD p-$1-discard sh -c "echo $3 > $SP/svc_reply_tx_discard" || exit 1
	./step.sh $LD p-$1-dry sh -c "echo $4 > $XP/tx_ri_dry" || exit 1
	./step.sh $LD p-$1-ri sh -c "echo $3 > $XP/tx_ri" || exit 1
	./step.sh $LD p-$1-vol sh -c "echo $2 > $SP/svc_reply_tx_volatile" || exit 1
}
# n:arm:volatile:discard and tx_ri:dry:what is counted
for r in 1838:C:Y:Y:N:links 1839:S:Y:Y:Y:mesh 1840:B:Y:N:N:mesh; do
	IFS=: read -r n a v d y w <<< "$r"
	O=$L/t2-r$n
	idle || { say "a client is connected"; exit 1; }
	arm $n $v $d $y
	say "t2-r$n $a (tx_volatile $v, discard and tx_ri $d, tx_ri_dry $y): READ pass, $w"
	if [ $w = links ]; then
		( at $n 12 && perf stat -a -x, -e $LE -o $O/links.txt -- sleep 20 > /dev/null 2>&1 ) &
	else
		( at $n 36 && perf stat -a -x, -e $ME -o $O/mesh.txt -- sleep 8 > /dev/null 2>&1 ) &
	fi
	bg=$!
	../FLAMEGRAPH/186-read-pass-profile/frame.sh $n > $L/ri3-205-$n.out 2>&1
	wait $bg
	./step.sh $LD p-$n-vol-N sh -c "echo N > $SP/svc_reply_tx_volatile"
	say "t2-r$n $a: $(grep 'check:' $L/ri3-205-$n.out | sed 's/.*check: //')"
	say "t2-r$n $a: $(grep ' DMA ' $L/ri3-205-$n.out | sed 's/^t2-r[0-9]*: //')"
	[ $w = mesh ] && mesh $n $a
	[ $w = links ] && say "t2-r$n $a: $(grep -c nodeid $O/links.txt) link counts in $O/links.txt"
done
for r in 1841:A:N:N 1842:C:Y:Y; do
	IFS=: read -r n a v d <<< "$r"
	idle || { say "a client is connected"; exit 1; }
	arm $n N $d N
	say "t2-r$n $a (tx_volatile $v, discard and tx_ri $d): READ pass with d2c.bt"
	BT=$D2C SRCV=$SNEW VOL=$v "$H/trace-lifo.sh" $n > $L/ri3-205-$n.out 2>&1
	grep -E 'check:|GB/s|^@d2c' $L/ri3-205-$n.out | cut -c1-400
done
