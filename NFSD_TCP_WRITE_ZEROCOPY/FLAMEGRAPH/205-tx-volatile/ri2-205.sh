#!/bin/bash
# ri2-205.sh: FLAMEGRAPH round 205 (Mike, 28 November: "do 2 then 1").
# RI's effect measured before TCP is changed for it: ri-205.sh's READ
# passes without its integrity run, which fails with forced loss
# (t2-r1825: a volatile socket still retransmits data the device has not
# let go of, which RI has dropped).  No loss is forced here and a READ
# pass only reads the rig's files, so a retransmit can at worst hand fio
# stale bytes, which it does not check; each pass's retransmits are
# counted beside it.  sunrpc 9812 and xeu 1ABD in, then framed READ
# passes with the mesh's counters:
#   t2-r1832  A  tx_volatile N
#   t2-r1833  B  tx_volatile Y (reused young, no RI)
#   t2-r1834  C  B with discard and tx_ri Y
#   t2-r1835  D  C with a least age of 150 us (N's order, with RI)
#   t2-r1836  C
#   t2-r1837  D
# then build 552's own sunrpc (85CE) and xeu (4FE2) back.
set -u
X=/home/serviceadmin/snitm/kernel/linux/NFSD_TCP_WRITE_ZEROCOPY/xeu-rig; cd "$X" || exit 1
. ./common.sh > /dev/null 2>&1
H=$(cd ../FLAMEGRAPH/205-tx-volatile && pwd)
LD=$L/ri2-205; mkdir -p $LD
XKO=$(find $L/kmod-xsight-16k-ri/x -name xeu.ko)
XNEW=1ABDC434C1196EDFF545B82 XOLD=4FE2E7FF217385CDB5D4BB2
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
for n in $(seq 1832 1837); do [ -e $L/t2-r$n ] && { say "t2-r$n exists"; exit 1; }; done
[ "$(modinfo -F srcversion $XKO)" = $XNEW ] || { say "the built xeu is not $XNEW"; exit 1; }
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
	for f in $XP/tx_ri $XP/tx_rci $SP/svc_reply_tx_discard $SP/svc_reply_tx_volatile; do [ -e $f ] && echo N > $f; done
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
	say "ri2-205 all done"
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
# n:arm:volatile:discard and tx_ri:least age
for r in 1832:A:N:N:0 1833:B:Y:N:0 1834:C:Y:Y:0 1835:D:Y:Y:150 1836:C:Y:Y:0 1837:D:Y:Y:150; do
	IFS=: read -r n arm v d a <<< "$r"
	O=$L/t2-r$n
	idle || { say "a client is connected"; exit 1; }
	./step.sh $LD p-$n-age sh -c "echo $a > $SP/svc_reply_tx_min_age_us" || exit 1
	./step.sh $LD p-$n-discard sh -c "echo $d > $SP/svc_reply_tx_discard" || exit 1
	./step.sh $LD p-$n-ri sh -c "echo $d > $XP/tx_ri" || exit 1
	./step.sh $LD p-$n-vol sh -c "echo $v > $SP/svc_reply_tx_volatile" || exit 1
	say "t2-r$n $arm (tx_volatile $v, discard and tx_ri $d, least age $a us): READ pass"
	nstat -n; rt0=$(nstat -az TcpRetransSegs TcpExtTCPTxVolatileLost TcpExtTCPLossProbes | awk 'NR > 1 {printf "%s ", $2}')
	( at $n 36 && perf stat -a -x, -e $ME -o $O/mesh.txt -- sleep 8 > /dev/null 2>&1 ) &
	bg=$!
	../FLAMEGRAPH/186-read-pass-profile/frame.sh $n > $L/ri2-205-$n.out 2>&1
	wait $bg
	./step.sh $LD p-$n-vol-N sh -c "echo N > $SP/svc_reply_tx_volatile"
	say "t2-r$n $arm: $(grep 'check:' $L/ri2-205-$n.out | sed 's/.*check: //')"
	say "t2-r$n $arm: $(grep ' DMA ' $L/ri2-205-$n.out | sed 's/^t2-r[0-9]*: //') | $(cat $SP/svc_reply_tx_volatile_stats)"
	mesh $n $arm
	say "t2-r$n $arm: retransmitted segments, volatile resets, loss probes: before $rt0, after $(nstat -az TcpRetransSegs TcpExtTCPTxVolatileLost TcpExtTCPLossProbes | awk 'NR > 1 {printf "%s ", $2}')"
done
