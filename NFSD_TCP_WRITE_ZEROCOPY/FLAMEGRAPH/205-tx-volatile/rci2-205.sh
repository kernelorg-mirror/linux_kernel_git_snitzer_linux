#!/bin/bash
# rci2-205.sh: FLAMEGRAPH round 205 (Mike, 28 November: "yes, run a
# couple more N/Y RCI pairs").  rci-205.sh's two Y passes read 81.20 and
# 79.07 GB/s, the second with the drives' reads 15.3 in flight as a
# reply's pages reused young: which is RCI's level?  As rci-205.sh
# without the integrity run (t2-r1814 passed): xeu 4ADD in, three more
# pairs of framed READ passes, tx_rci N and Y in turns (t2-r1819 to
# r1824) with the mesh's counters, then build 552's own xeu back.
set -u
X=/home/serviceadmin/snitm/kernel/linux/NFSD_TCP_WRITE_ZEROCOPY/xeu-rig; cd "$X" || exit 1
. ./common.sh > /dev/null 2>&1
H=$(cd ../FLAMEGRAPH/205-tx-volatile && pwd)
LD=$L/rci2-205; mkdir -p $LD
KO=$(find $L/kmod-xsight-16k-rci/x -name xeu.ko)
NEW=4ADDC596A22B5CC9F253B80 OLD=4FE2E7FF217385CDB5D4BB2
U=/lib/modules/$(uname -r)/updates
RCI=/sys/module/xeu/parameters/tx_rci
export EXP_XEU_RELEASE=17
say() { echo "$(date +%T) $*"; }
idle() { [ "$(ss -Htn state established '( sport = :2049 )' | wc -l)" = 0 ]; }
pings() { local r=0; for d in 192.168.1.106 192.168.0.106; do ping -c3 -W2 $d > /dev/null || { say "$d does not answer"; r=1; }; done; return $r; }
for n in $(seq 1819 1824); do [ -e $L/t2-r$n ] && { say "t2-r$n exists"; exit 1; }; done
[ "$(cat /sys/kernel/kexec_crash_loaded)" = 1 ] || { say "kdump not armed"; exit 1; }
idle || { say "a client is connected"; exit 1; }
[ "$(cat /sys/module/xeu/srcversion)" = $OLD ] || { say "xeu is not $OLD"; exit 1; }
[ "$(modinfo -F srcversion $KO)" = $NEW ] || { say "the built xeu is not $NEW"; exit 1; }
[ "$(cat /sys/module/sunrpc/srcversion)" = 85CEBC69F9D9B2FC91634A0 ] || { say "sunrpc is not 85CE"; exit 1; }
./settled.sh audit rest 2>&1 | tail -1 | grep -q 'the settled setting' || { say "not settled"; exit 1; }
pings || exit 1
reload() {	# reload <tag>: xeu as modprobe finds it, both ports set up again
	idle || { say "NFS connections are up: no reload"; exit 1; }
	./step.sh $LD xeu-rmmod-$1 rmmod xeu || { say "rmmod xeu failed"; exit 1; }
	./step.sh $LD xeu-modprobe-$1 modprobe xeu || { say "modprobe xeu failed"; exit 1; }
	sleep 10
	./step.sh $LD port-a-$1 ./port-setup.sh enp161s0f0 0 > /dev/null || { say "port a's setup failed"; exit 1; }
	./step.sh $LD port-b-$1 ./port-setup.sh enp164s0f0 56 > /dev/null || { say "port b's setup failed"; exit 1; }
	say "xeu $(cat /sys/module/xeu/srcversion); $(./settled.sh apply 2>&1 | tail -1)"
	pings || { say "a port is dead after the reload: stopping"; exit 1; }
	say "both ports answer"
}
back() {
	[ "$(cat /sys/module/xeu/srcversion)" = $OLD ] && return
	say "back: build 552's own xeu"
	./step.sh $LD rci-off sh -c "echo N > $RCI"
	./step.sh $LD un-rm rm -f $U/xeu.ko
	./step.sh $LD un-depmod depmod -a
	reload stock
	[ "$(cat /sys/module/xeu/srcversion)" = $OLD ] || say "xeu is $(cat /sys/module/xeu/srcversion), not $OLD"
	say "updates/ $(ls -A $U | wc -l) files; $(./settled.sh audit rest 2>&1 | tail -1)"
}
./step.sh $LD in-cp cp $KO $U/xeu.ko || exit 1
./step.sh $LD in-depmod depmod -a || exit 1
[ "$(modinfo -F srcversion xeu)" = $NEW ] || { say "modprobe would not load $NEW"; rm -f $U/xeu.ko; depmod -a; exit 1; }
reload rci
[ "$(cat /sys/module/xeu/srcversion)" = $NEW ] && [ -e $RCI ] || { say "xeu $NEW is not loaded"; back; exit 1; }

at() { for i in $(seq 3000); do [ -f $L/t2-r$1/run/wire-sec.tsv ] && [ $(wc -l < $L/t2-r$1/run/wire-sec.tsv) -ge $2 ] && return 0; sleep 0.2; done; return 1; }
ME=arm_cmn/dtc_cycles/,arm_cmn/hnf_mc_reqs/,arm_cmn/hnf_cache_miss/,arm_cmn/hnf_slc_eviction/
ME=$ME,arm_cmn/hnf_txdat_stall/,arm_cmn/hnf_txrsp_stall/,arm_cmn/hnf_pocq_addrhaz/
ME=$ME,arm_cmn/rnid_s0_rdata_beats/,arm_cmn/rnid_s0_wdata_beats/
for r in 1819:N 1820:Y 1821:N 1822:Y 1823:N 1824:Y; do
	IFS=: read -r n v <<< "$r"
	O=$L/t2-r$n
	idle || { say "a client is connected"; back; exit 1; }
	./step.sh $LD rci-$n-$v sh -c "echo $v > $RCI" || { back; exit 1; }
	say "t2-r$n tx_rci $(cat $RCI): READ pass"
	( at $n 36 && perf stat -a -x, -e $ME -o $O/mesh.txt -- sleep 8 > /dev/null 2>&1 ) &
	bg=$!
	../FLAMEGRAPH/186-read-pass-profile/frame.sh $n > $L/rci2-205-$n.out 2>&1
	wait $bg
	say "t2-r$n $v: $(grep 'check:' $L/rci2-205-$n.out | sed 's/.*check: //')"
	say "t2-r$n $v: $(grep ' DMA ' $L/rci2-205-$n.out | sed 's/^t2-r[0-9]*: //')"
	awk -F, '$3 ~ /arm_cmn/ {e = $3; gsub(/arm_cmn\/|\//, "", e); v[e] = $1}
		END {c = v["dtc_cycles"]; printf "mesh: memory requests %.0f M/s, cache misses %.0f, evictions %.0f, data stalls %.1f%% of 64 HN-F cycles, address hazards %.1f, PCIe beats r/w %.0f / %.0f\n",
			v["hnf_mc_reqs"] / 8e6, v["hnf_cache_miss"] / 8e6, v["hnf_slc_eviction"] / 8e6, c ? 100 * v["hnf_txdat_stall"] / (64 * c) : 0,
			v["hnf_pocq_addrhaz"] / 8e6, v["rnid_s0_rdata_beats"] / 8e6, v["rnid_s0_wdata_beats"] / 8e6}' $O/mesh.txt |
		sed "s/^/$(date +%T) t2-r$n $v: /"
done
back
say "kernel warnings since the reload: $(dmesg | sed -n '/zc-step xeu-rmmod-rci: start/,$p' | grep -cE 'WARNING:|BUG:|Oops')"
say "rci2-205 all done"
