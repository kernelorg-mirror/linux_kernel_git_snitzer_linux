#!/bin/bash
# ri-pass-205.sh: FLAMEGRAPH round 205 (Mike, 28 November: "use this
# kernel with RI fully enabled to collect a WRITE, READ and IOPS pass
# and record in 205 README").  On build 553 (938e97d2f1c1d's
# tcp_sock_set_tx_read_once() and sunrpc's svc_reply_tx_discard), with
# ri-boot-205.sh's xeu 406B (tx_ri) in updates/, at arm C:
# svc_reply_tx_volatile, svc_reply_tx_discard and tx_ri Y, no least age.
#   t2-r1850  WRITE pass (write-check.sh)
#   t2-r1851  READ pass with the frame (186's frame.sh)
#   t2-r1852  IOPS (settled-iops.sh run nfs4k.sh <n>:96)
# A pass that says RERUN is run once more at the next number.  Then
# build 553's own xeu back, updates/ empty.  No loss is forced.
set -u
X=/home/serviceadmin/snitm/kernel/linux/NFSD_TCP_WRITE_ZEROCOPY/xeu-rig; cd "$X" || exit 1
. ./common.sh > /dev/null 2>&1
LD=$L/ri-pass-205; mkdir -p $LD
XOLD=$(cat /sys/module/xeu/srcversion)
SOLD=$(cat /sys/module/sunrpc/srcversion)
XKO=$(find $L/ri-boot-205/kmod/x -name xeu.ko); XNEW=406BDFC8AD5F540EBDBA1D1
U=/lib/modules/$(uname -r)/updates
SP=/sys/module/sunrpc/parameters XP=/sys/module/xeu/parameters
export EXP_XEU_RELEASE=17
say() { echo "$(date +%T) $*"; }
idle() { [ "$(ss -Htn state established '( sport = :2049 )' | wc -l)" = 0 ]; }
pings() { local r=0; for d in 192.168.1.106 192.168.0.106; do ping -c3 -W2 $d > /dev/null || { say "$d does not answer"; r=1; }; done; return $r; }
settled() { ./settled.sh apply 2>&1 | tail -1 | grep -v BAD | grep -q 'the settled setting'; }
for n in $(seq 1850 1855); do [ -e $L/t2-r$n ] && { say "t2-r$n exists"; exit 1; }; done
idle || { say "a client is connected"; exit 1; }
grep -qw tcp_sock_set_tx_read_once /proc/kallsyms || { say "this kernel has no tcp_sock_set_tx_read_once"; exit 1; }
[ "$(ls -A $U | wc -l)" = 0 ] || { say "updates/ is not empty: $(ls -A $U | tr '\n' ' ')"; exit 1; }
[ "$(modinfo -F srcversion $XKO)" = $XNEW ] || { say "$XKO is not xeu $XNEW"; exit 1; }
pings || exit 1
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
	say "kernel warnings since the swap: $(dmesg | sed -n '/zc-step xp-cp: start/,$p' | grep -cE 'WARNING:|BUG:|Oops')"
	say "ri-pass-205 all done"
}
trap back EXIT

[ "$(cat /sys/kernel/kexec_crash_loaded)" = 1 ] || { say "kdump not armed"; exit 1; }
say "kernel $(uname -r), sunrpc $SOLD, xeu $XOLD; swap: xeu $XNEW into updates/"
./step.sh $LD xp-cp cp $XKO $U/xeu.ko || exit 1
./step.sh $LD x-depmod depmod -a || exit 1
[ "$(modinfo -F srcversion xeu)" = $XNEW ] || { say "modprobe would not load $XNEW"; exit 1; }
reload ri || exit 1
[ "$(cat /sys/module/xeu/srcversion)" = $XNEW ] && [ -e $XP/tx_ri ] || { say "xeu $XNEW is not loaded"; exit 1; }
settled || { say "not settled: $(./settled.sh apply 2>&1 | tail -1)"; exit 1; }

armc() {	# arm C: tx_volatile, discard and tx_ri Y
	./step.sh $LD c-$1-age sh -c "echo 0 > $SP/svc_reply_tx_min_age_us" || exit 1
	./step.sh $LD c-$1-discard sh -c "echo Y > $SP/svc_reply_tx_discard" || exit 1
	./step.sh $LD c-$1-ri sh -c "echo Y > $XP/tx_ri" || exit 1
	./step.sh $LD c-$1-vol sh -c "echo Y > $SP/svc_reply_tx_volatile" || exit 1
}
state() { echo "tx_volatile $(cat $SP/svc_reply_tx_volatile), discard $(cat $SP/svc_reply_tx_discard), tx_ri $(cat $XP/tx_ri), TCPTxVolatileLost $(nstat -az TcpExtTCPTxVolatileLost | awk "/TxVolatileLost/ {print \$2}"), retransmits $(nstat -az TcpRetransSegs | awk "/RetransSegs/ {print \$2}")"; }
n=1850
pass() {	# pass <kind>: one pass at arm C at run n, n advanced
	idle || { say "a client is connected"; exit 1; }
	armc $n
	say "t2-r$n $1 at C: $(state)"
	case $1 in
	WRITE)	./write-check.sh $n > $L/ri-pass-205-$n.out 2>&1
		r=$(grep -E 'PASS|FAIL|RERUN' $L/ri-pass-205-$n.out | tail -1);;
	READ)	../FLAMEGRAPH/186-read-pass-profile/frame.sh $n > $L/ri-pass-205-$n.out 2>&1
		r=$(grep 'check:' $L/ri-pass-205-$n.out | sed 's/.*check: //')
		say "t2-r$n READ: $(grep ' DMA ' $L/ri-pass-205-$n.out | sed 's/^t2-r[0-9]*: //')";;
	IOPS)	./settled-iops.sh run ../FLAMEGRAPH/108-4k-randread/nfs4k.sh $n:96 > $L/ri-pass-205-$n.out 2>&1
		r=$(grep -h 'M IOPS' $L/ri-pass-205-$n.out | tail -1 | sed 's/ | files.*//; s/^.*: exit/exit/');;
	esac
	say "t2-r$n $1: $r"
	say "t2-r$n after: $(state)"
	n=$((n + 1))
	case "$r" in *RERUN*) return 1;; esac
	return 0
}
pass WRITE || pass WRITE
pass READ || pass READ
pass IOPS
say "kernel warnings since the swap: $(dmesg | sed -n '/zc-step xp-cp: start/,$p' | grep -cE 'WARNING:|BUG:|Oops'), $(dmesg | sed -n '/zc-step xp-cp: start/,$p' | grep -c 'xemi_tx_poll.*exceeded budget') of them xsl_emi's"
