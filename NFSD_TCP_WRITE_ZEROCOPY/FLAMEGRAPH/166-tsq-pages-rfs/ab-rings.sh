#!/bin/bash
# ab-rings.sh: FLAMEGRAPH round 166 (c), the RFS hand-off removed: the
# card's rings on nfsd's CPUs, no RPS or RFS, and each connection's work
# item placed on the CPU of its first receive (sunrpc.svc_rtc_place_rx Y,
# "SUNRPC: Let an rtc connection be placed on its first receive's CPU"),
# so RSS chooses the CPU and a frame is received, goes through TCP and is
# answered on one CPU.  The server's stack from the tip is built into
# /dev/shm/zc-svcstack-place and swapped in first (the stack before is
# kept in /dev/shm/zc-stack-pre-place/).
#
# B: the settled IOPS setting, 4 rings a port on 0-7 and 56-63, RFS.
# R: xeu reloaded with num_rings=24, 24 rings of 16 a port (384 receive
#    buffers a port, against the settled load's 4 x 128 = 512), Rx-i and
#    Tx-i of port a on CPU 8 + i and of port b on 32 + i
#    (EXP_RING_CPUS_A/B, ring-irqs.sh), xps by receive queue as settled,
#    EXP_RFS=0, svc_rtc_place_rx Y.  The audit does not hold the
#    interrupts (EXP_LAYOUT).
# B R R B, t2-r1266 to r1269, each round 151's packets.sh (per-READ
# counts, each ring's frames a second); xeu back at num_rings=4 at the end.
cd /home/serviceadmin/snitm/kernel/linux/NFSD_TCP_WRITE_ZEROCOPY/xeu-rig || exit 1
. ./common.sh > /dev/null 2>&1
G=/var/tmp/zc-run-logs/541; S=/dev/shm/zc-svcstack-place; K=/dev/shm/zc-stack-pre-place
U=/lib/modules/$(uname -r)/updates; PRX=/sys/module/sunrpc/parameters/svc_rtc_place_rx
say() { echo "$(date +%T) $*"; }
idle() { [ "$(ss -Htn state established '( sport = :2049 )' | wc -l)" = 0 ]; }
pings() { for p in a b; do ping -c2 -W2 -I ${PDEVS[$p]} ${CLIP[$p]} > /dev/null && echo "$p ok" || echo "$p NO REPLY"; done | paste -sd' '; }
rings() { for d in enp161s0f0 enp164s0f0; do echo "$d $(ethtool -l $d | awk '/^Combined:/ {v = $2} END {print v}') x $(ethtool -g $d | awk '/^RX:/ {v = $2} END {print v}')"; done | paste -sd' '; }
reload() {	# reload <num_rings> <tag>
	idle || { say "NFS connections are up: no reload"; exit 1; }
	./step.sh $G xeu-rmmod-$2 rmmod xeu || exit 1
	./step.sh $G xeu-modprobe-$2 modprobe xeu num_rings=$1 || exit 1
	sleep 10
	say "xeu loaded: srcversion $(cat /sys/module/xeu/srcversion), num_rings $(cat /sys/module/xeu/parameters/num_rings), max $(ethtool -l enp161s0f0 | awk '/^Combined:/ {print $2; exit}')"
}
armR() {
	export EXP_XEU_num_rings=24 EXP_RINGS=24 ENTRIES=16 EXP_ENTRIES=16 EXP_RFS=0 \
	       EXP_RING_CPUS_A=8-31 EXP_RING_CPUS_B=32-55 EXP_LAYOUT="rings on nfsd's CPUs, round 166"
	./step.sh $G rings-a ./port-setup.sh enp161s0f0 0 16 > /dev/null || exit 1
	./step.sh $G rings-b ./port-setup.sh enp164s0f0 56 16 > /dev/null || exit 1
	echo Y > $PRX
}
armB() {
	unset EXP_XEU_num_rings EXP_RINGS ENTRIES EXP_ENTRIES EXP_RFS EXP_RING_CPUS_A EXP_RING_CPUS_B EXP_LAYOUT
	echo N > $PRX
}
io() {	# io <n> <arm>
	say "t2-r$1 arm $2: $(./settled-iops.sh apply 2>&1 | tail -1 | cut -c1-120); rings $(rings); place_rx $(cat $PRX); pings $(pings)"
	./step.sh $G rings-$1 ../FLAMEGRAPH/151-packets/packets.sh $1 > $G/t2-r$1.log 2>&1
	line=$(grep -E "t2-r$1 " $G/t2-r$1.log | tail -1)
	say "$(echo "$line" | cut -d' ' -f2- | cut -c1-250)"
	echo "$line" | awk -v n=$1 '{ for (i = 1; i <= NF; i++) { if ($i == "IOPS") m = $(i - 2); if ($i == "busy") { k++; if (k == 1) s = $(i + 1); if (k == 2) c = $(i + 1) } } sub("%", "", s); sub("%", "", c); printf "t2-r%s: server %.2f us, client %.2f us of CPU a READ\n", n, s / 100 * 64 / m, c / 100 * 48 / m }'
	grep -E "^(link_rx_pkts|TcpOutSegs|softirq_NET_RX_(ring|other)|softnet_rps_ipis_other|ring rx)" $L/t2-r$1/packets.txt | sed 's/^/    /'
	for d in enp161s0f0 enp164s0f0; do echo "    $d drops: $(ethtool -S $d 2>/dev/null | awk '/(drop|alloc_fail|missed)/ && $2 > 0 {printf "%s%s", $0, ";"}' | tr -s ' ' | cut -c1-200)"; done
}
for n in $(seq 1266 1269); do [ -e $L/t2-r$n ] && { say "t2-r$n exists"; exit 1; }; done
[ "$(cat /sys/kernel/kexec_crash_loaded)" = 1 ] || { say "kdump not armed"; exit 1; }
idle || { say "NFS connections are up"; exit 1; }
say "tree $(git -C ../.. log --oneline -1 -- net/sunrpc include/linux/sunrpc)"
rm -rf $K && mkdir -p $K && (cd $U && cp $(cat .svcstack) $K/) && say "kept: $(ls $K | wc -l) modules in $K ($(modinfo -F srcversion $K/sunrpc.ko))"
./step.sh $G swap-place env STACK=$S/stack SUNRPC_KO=none ./swap-sunrpc.sh > /dev/null 2>&1
[ "$(cat /sys/module/sunrpc/srcversion)" = "$(modinfo -F srcversion $S/stack/sunrpc.ko)" ] && [ -e $PRX ] || { say "the new sunrpc is not loaded"; exit 1; }
say "now: sunrpc $(cat /sys/module/sunrpc/srcversion), nfsd $(cat /sys/module/nfsd/srcversion); $(./settled.sh apply 2>&1 | tail -1)"
armB; io 1266 B
reload 24 r24; armR; io 1267 R; io 1268 R
armB; reload 4 r4
./step.sh $G back-a ./port-setup.sh enp161s0f0 0 > /dev/null
./step.sh $G back-b ./port-setup.sh enp164s0f0 56 > /dev/null
io 1269 B
say "back: $(./settled.sh apply 2>&1 | tail -1); rings $(rings); xeu num_rings $(cat /sys/module/xeu/parameters/num_rings); pings $(pings)"
say "ab-rings all done"
