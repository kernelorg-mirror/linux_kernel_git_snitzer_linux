#!/bin/bash
# ri-boot-205.sh: FLAMEGRAPH round 205, on tardis2's boot into the
# kernel Mike builds from the tip with TCP's change for RI (Mike, 28
# November: "I would like to follow through with an integrity run that
# is safe with RI before we then set it aside ... I want the TCP fix in
# and I'll build a new kernel with gitlab").  That kernel has
# 938e97d2f1c1d (tcp_sock_set_tx_read_once(): any retransmit of data
# resets the connection) and sunrpc's svc_reply_tx_discard, which sets
# it on a connection as it is accepted and marks its reply pages.  The
# RI integrity run of t2-r1825 failed without it: 5 verify errors in a
# read with 0.05% loss.  After the boot's own checks (kdump, both ports,
# bringup.sh, settled.sh apply):
#   build     xeu for this kernel with round 205's three patches (tx_rci,
#             tx_ri, tx_ri_dry) after the rpmtree's, into updates/, loaded
#   t2-r1843  integrity (stage1-verify.sh: tx_volatile Y, fio verify,
#             clean and with 0.05% loss for 5 s) at svc_reply_tx_discard
#             and tx_ri Y
#   t2-r1844  the same with 0.1% loss for 20 s
#   back      the kernel's own xeu, updates/ empty
# It passes with 0 verify errors in every phase and TCPTxVolatileLost
# up in the lossy reads.  No READ pass is run: RI is set aside after
# this until Xsight answers X10's question 8.
set -u
X=/home/serviceadmin/snitm/kernel/linux/NFSD_TCP_WRITE_ZEROCOPY/xeu-rig; cd "$X" || exit 1
. ./common.sh > /dev/null 2>&1
H=$(cd ../FLAMEGRAPH/205-tx-volatile && pwd)
LD=$L/ri-boot-205; mkdir -p $LD
XOLD=$(cat /sys/module/xeu/srcversion)
SOLD=$(cat /sys/module/sunrpc/srcversion)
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
for n in 1843 1844; do [ -e $L/t2-r$n ] && { say "t2-r$n exists"; exit 1; }; done
idle || { say "a client is connected"; exit 1; }
grep -qw tcp_sock_set_tx_read_once /proc/kallsyms || { say "this kernel has no tcp_sock_set_tx_read_once: not the kernel from the tip"; exit 1; }
[ -e $SP/svc_reply_tx_discard ] || { say "this sunrpc has no svc_reply_tx_discard"; exit 1; }
[ "$(ls -A $U | wc -l)" = 0 ] || { say "updates/ is not empty: $(ls -A $U | tr '\n' ' ')"; exit 1; }
./settled.sh audit rest 2>&1 | tail -1 | grep -q 'the settled setting' || { say "not settled"; exit 1; }
pings || exit 1
# The xeu for this kernel: the rpmtree's spec and patches with round
# 205's three after them.
R=$LD/rpmtree; rm -rf $R; mkdir -p $R/xsight
cp /home/serviceadmin/snitm/kernel/kernel-rpmtree/xsight/*.patch /home/serviceadmin/snitm/kernel/kernel-rpmtree/xsight/xsight.spec $R/xsight/
last=$(grep -E '^Patch[0-9]+:' $R/xsight/xsight.spec | tail -1 | sed 's/:.*//'); k=${last#Patch}
for p in xeu-set-RCI-on-transmitted-page-fragments-with-tx_rci.patch xeu-set-RI-on-the-whole-lines-of-marked-pages-with-tx_ri.patch xeu-cut-for-RI-without-setting-it-with-tx_ri_dry.patch; do
	cp $H/$p $R/xsight/; k=$((k + 1))
	sed -i "/^$last:/a Patch$k:        $p" $R/xsight/xsight.spec; last=Patch$k
done
RPMTREE=$R T=$LD/kmod ./build-kmod.sh > $LD/build-kmod.out 2>&1 || { say "the xeu build failed: $(tail -3 $LD/build-kmod.out)"; exit 1; }
rm -rf $LD/kmod/BUILD
XKO=$(find $LD/kmod/x -name xeu.ko); XNEW=$(modinfo -F srcversion $XKO)
modinfo $XKO | grep -q 'parm: *tx_ri:' || { say "the built xeu has no tx_ri"; exit 1; }
say "kernel $(uname -r), sunrpc $SOLD, xeu $XOLD; built xeu $XNEW with tx_ri"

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
	say "kernel warnings since the swap: $(dmesg | sed -n '/zc-step x-cp: start/,$p' | grep -cE 'WARNING:|BUG:|Oops')"
	say "ri-boot-205 all done"
}
trap back EXIT

[ "$(cat /sys/kernel/kexec_crash_loaded)" = 1 ] || { say "kdump not armed"; exit 1; }
[ -e $XP/tx_rci ] && echo N > $XP/tx_rci
say "swap: xeu $XNEW into updates/"
./step.sh $LD x-cp cp $XKO $U/xeu.ko || exit 1
./step.sh $LD x-depmod depmod -a || exit 1
[ "$(modinfo -F srcversion xeu)" = $XNEW ] || { say "modprobe would not load $XNEW"; exit 1; }
reload ri || exit 1
[ "$(cat /sys/module/xeu/srcversion)" = $XNEW ] && [ -e $XP/tx_ri ] || { say "xeu $XNEW is not loaded"; exit 1; }
settled || { say "not settled: $(./settled.sh apply 2>&1 | tail -1)"; exit 1; }

./step.sh $LD discard-Y sh -c "echo Y > $SP/svc_reply_tx_discard" || exit 1
./step.sh $LD ri-Y sh -c "echo Y > $XP/tx_ri" || exit 1
ok=1
for r in 1843:0.05%:5 1844:0.1%:20; do
	IFS=: read -r n loss secs <<< "$r"
	idle || { say "a client is connected"; exit 1; }
	say "t2-r$n: integrity at svc_reply_tx_discard $(cat $SP/svc_reply_tx_discard), tx_ri $(cat $XP/tx_ri), loss $loss for $secs s"
	LOSS=$loss LOSS_S=$secs "$H/stage1-verify.sh" $n > $L/t2-r$n.log 2>&1
	cat $L/t2-r$n/verify.txt
	grep -q 'read-loss: fio rc=0, verify errors 0' $L/t2-r$n/verify.txt &&
		grep -q 'read-clean: fio rc=0, verify errors 0' $L/t2-r$n/verify.txt &&
		grep -q 'write: fio rc=0, verify errors 0' $L/t2-r$n/verify.txt || { say "t2-r$n: INTEGRITY FAILED with RI"; ok=0; break; }
	say "t2-r$n: integrity holds with RI"
done
[ $ok = 1 ] && say "RI with tcp_sock_set_tx_read_once(): integrity holds in both runs"
