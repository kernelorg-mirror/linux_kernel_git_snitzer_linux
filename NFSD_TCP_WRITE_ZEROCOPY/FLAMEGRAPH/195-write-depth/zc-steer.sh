#!/bin/bash
# zc-steer.sh <save|align|arfs|restore>: FLAMEGRAPH round 195, the client's
# receive and transmit steering on its two data ports (ens3np0, ens6np0;
# mlx5, 48 channels each), copied to the client as /root/zc-steer.sh and
# run there by twoport.sh's CLI_PREP and CLI_UNPREP.
#   save     record each completion interrupt's affinity, ntuple, the RFS
#            table and each receive queue's flow count, at rest, into
#            /root/zc-steer-saved.txt (once; refuses to overwrite)
#   align    each channel's interrupt (mlx5_comp<i>) on the CPU of its
#            transmit queue tx-i's XPS map, so a sent skb is completed and
#            freed on the CPU that sent it, and a receive queue's packets
#            are handled there too
#   arfs     align, and accelerated RFS: ntuple on, 32768 socket flow
#            entries, 1024 a receive queue, so the NIC steers each
#            connection's receive to the queue of the CPU that consumes it
#   arfsonly accelerated RFS as arfs, the interrupts left where irqbalance
#            put them (Mike: "what about only enabling aRFS")
#   arfsnoxps arfsonly, and every transmit queue's XPS map cleared, so
#            the transmit queue is chosen by the flow's hash (Mike: "so
#            don't use XPS")
#   restore  everything as saved (XPS from /root/zc-steer-xps.txt, saved
#            at rest by savexps)
# irqbalance is stopped by twoport.sh before CLI_PREP and started after
# CLI_UNPREP.  Each mode ends with one line saying what it did.
set -u
DEVS="ens3np0 ens6np0" S=/root/zc-steer-saved.txt
irqs() {	# irqs <dev>: "<i> <irq>" for each completion channel, in order
	local b; b=$(basename "$(readlink /sys/class/net/$1/device)")
	awk -v b="$b" '$NF ~ ("^mlx5_comp[0-9]+@pci:" b "$") {sub(/:/, "", $1); n = $NF; sub(/^mlx5_comp/, "", n); sub(/@.*/, "", n); print n, $1}' /proc/interrupts
}
xpscpu() {	# xpscpu <dev> <i>: the one CPU of tx-i's XPS map
	python3 -c "import sys; m = int(sys.argv[1].replace(',', ''), 16); print(m.bit_length() - 1 if m and m & (m - 1) == 0 else -1)" \
		"$(cat /sys/class/net/$1/queues/tx-$2/xps_cpus)"
}
align() {
	local d i irq c n=0
	for d in $DEVS; do
		while read -r i irq; do
			c=$(xpscpu $d $i); [ "$c" -ge 0 ] || { echo "$d tx-$i's XPS map is not one CPU"; return 1; }
			echo $c > /proc/irq/$irq/smp_affinity_list || return 1
			n=$((n + 1))
		done < <(irqs $d)
	done
	echo "aligned $n interrupts to their queues' XPS CPUs"
}
case ${1:?save, savexps, align, arfs, arfsonly, arfsnoxps or restore} in
save)
	[ -e $S ] && { echo "$S exists; not overwriting"; exit 1; }
	{
		for d in $DEVS; do
			irqs $d | while read -r i irq; do echo "irq $irq $(cat /proc/irq/$irq/smp_affinity_list)"; done
			echo "ntuple $d $(ethtool -k $d | awk '/^ntuple-filters:/ {print $2}')"
			for q in /sys/class/net/$d/queues/rx-*; do echo "flow $q $(cat $q/rps_flow_cnt)"; done
		done
		echo "entries $(cat /proc/sys/net/core/rps_sock_flow_entries)"
	} > $S
	echo "saved $(grep -c '^irq' $S) interrupts, $(grep -c '^flow' $S) receive queues to $S"
	;;
align)
	align || exit 1
	;;
savexps)
	X=/root/zc-steer-xps.txt
	[ -e $X ] && { echo "$X exists; not overwriting"; exit 1; }
	for d in $DEVS; do for q in /sys/class/net/$d/queues/tx-*; do echo "$q $(cat $q/xps_cpus)"; done; done > $X
	echo "saved $(wc -l < $X) transmit queues' XPS maps to $X"
	;;
arfsonly|arfsnoxps)
	for d in $DEVS; do ethtool -K $d ntuple on || exit 1; done
	echo 32768 > /proc/sys/net/core/rps_sock_flow_entries
	for d in $DEVS; do for q in /sys/class/net/$d/queues/rx-*; do echo 1024 > $q/rps_flow_cnt; done; done
	x=kept
	if [ $1 = arfsnoxps ]; then
		[ -e /root/zc-steer-xps.txt ] || { echo "no saved XPS maps"; exit 1; }
		for d in $DEVS; do for q in /sys/class/net/$d/queues/tx-*; do echo 0 > $q/xps_cpus || exit 1; done; done
		x="cleared on $(for d in $DEVS; do for q in /sys/class/net/$d/queues/tx-*; do [ -z "$(tr -d ',0' < $q/xps_cpus)" ] && echo; done; done | wc -l) queues"
	fi
	echo "aRFS only: ntuple $(for d in $DEVS; do ethtool -k $d | awk '/^ntuple-filters:/ {printf "%s ", $2}'; done)entries $(cat /proc/sys/net/core/rps_sock_flow_entries), XPS $x"
	;;
arfs)
	align || exit 1
	for d in $DEVS; do ethtool -K $d ntuple on || exit 1; done
	echo 32768 > /proc/sys/net/core/rps_sock_flow_entries
	for d in $DEVS; do for q in /sys/class/net/$d/queues/rx-*; do echo 1024 > $q/rps_flow_cnt; done; done
	echo "aligned, and aRFS: ntuple $(for d in $DEVS; do ethtool -k $d | awk '/^ntuple-filters:/ {printf "%s ", $2}'; done)entries $(cat /proc/sys/net/core/rps_sock_flow_entries)"
	;;
restore)
	[ -e $S ] || { echo "nothing saved in $S"; exit 1; }
	while read -r k a b; do
		case $k in
		irq) echo $b > /proc/irq/$a/smp_affinity_list ;;
		ntuple) ethtool -K $a ntuple $b ;;
		flow) echo $b > $a/rps_flow_cnt ;;
		entries) echo $a > /proc/sys/net/core/rps_sock_flow_entries ;;
		esac
	done < $S
	[ -e /root/zc-steer-xps.txt ] && while read -r q m; do echo $m > $q/xps_cpus; done < /root/zc-steer-xps.txt
	echo "restored $(grep -c '^irq' $S) interrupts, ntuple, the RFS table and $(grep -c '^flow' $S) queues' flow counts"
	;;
esac
