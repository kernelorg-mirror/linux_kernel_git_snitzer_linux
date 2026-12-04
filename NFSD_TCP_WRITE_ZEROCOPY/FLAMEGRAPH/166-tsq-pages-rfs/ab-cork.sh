#!/bin/bash
# ab-cork.sh <n>:<B|N>[:bpf] ...: FLAMEGRAPH round 166 (a), TCP autocorking
# and TSQ (Mike, 20 November: "do 1 - 3 of What stands out", "so a, b and
# c items and anything else that is associated").  B: net.ipv4.
# tcp_autocorking 1 (settled); N: 0, so a short reply goes out from nfsd's
# CPU at once instead of waiting for a TX completion to send it from the
# ring's CPU (tcp_wfree, tcp_tsq_workfn).  Each run round 151's packets.sh
# (nfs4k.sh at iodepth 96 under settled-iops.sh, per-READ counts from the
# load's eighth second); with :bpf, 2 s of tsq.bt from the load's 19th
# second, after the mpstat window.  IOPS runs only: the passes stay at 1.
cd /home/serviceadmin/snitm/kernel/linux/NFSD_TCP_WRITE_ZEROCOPY/xeu-rig || exit 1
. ./common.sh > /dev/null 2>&1
G=/var/tmp/zc-run-logs/541; P=../FLAMEGRAPH/166-tsq-pages-rfs
DEF="net.core.rmem_max=268435456;net.core.wmem_max=268435456;net.ipv4.tcp_rmem=4096 1048576 268435456;net.ipv4.tcp_wmem=4096 1048576 268435456"
say() { echo "$(date +%T) $*"; }
for run in "$@"; do [ -e $L/t2-r${run%%:*} ] && { say "t2-r${run%%:*} exists"; exit 1; }; done
for run in "$@"; do
	IFS=: read n arm bpf <<< "$run"
	case $arm in B) v=1 ;; N) v=0 ;; *) echo "ab-cork.sh <n>:<B|N>[:bpf] ..."; exit 1 ;; esac
	export EXP_SYSCTL="$DEF;net.ipv4.tcp_autocorking=$v"
	say "t2-r$n arm $arm: tcp_autocorking $v"
	./step.sh $G cork-$n $P/../151-packets/packets.sh $n > $G/t2-r$n.log 2>&1 & pid=$!
	if [ "$bpf" = bpf ]; then
		W=$L/t2-r$n/run/wire-sec.tsv
		until { [ -f $W ] && [ $(wc -l < $W) -ge 19 ]; } || ! kill -0 $pid 2>/dev/null; do sleep 0.2; done
		kill -0 $pid 2>/dev/null && bpftrace -q $P/tsq.bt > $L/t2-r$n/tsq-bpf.txt 2>&1
	fi
	wait $pid
	line=$(grep -E "t2-r$n " $G/t2-r$n.log | tail -1)
	say "$(echo "$line" | cut -d' ' -f2- | cut -c1-260)"
	echo "$line" | awk -v n=$n '{ for (i = 1; i <= NF; i++) { if ($i == "IOPS") m = $(i - 2); if ($i == "busy") { k++; if (k == 1) s = $(i + 1); if (k == 2) c = $(i + 1) } } sub("%", "", s); sub("%", "", c); printf "t2-r%s: server %.2f us, client %.2f us of CPU a READ\n", n, s / 100 * 64 / m, c / 100 * 48 / m }'
	grep -E "^(nfs3_read|link_rx_pkts|link_tx_pkts|TcpOutSegs|TcpExtTCPAutoCorking|softirq_NET_RX_(ring|other)|softnet_rps_ipis_other) " $L/t2-r$n/packets.txt | sed 's/^/    /'
	[ -s $L/t2-r$n/tsq-bpf.txt ] && grep -v '^$' $L/t2-r$n/tsq-bpf.txt | sed 's/^/    bpftrace 2 s: /'
done
unset EXP_SYSCTL
say "ab-cork done: $(./settled.sh apply 2>&1 | tail -1 | cut -c1-80); tcp_autocorking $(sysctl -n net.ipv4.tcp_autocorking)"
