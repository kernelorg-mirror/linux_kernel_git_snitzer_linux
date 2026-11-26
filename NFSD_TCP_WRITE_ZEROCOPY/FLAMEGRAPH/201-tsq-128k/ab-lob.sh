#!/bin/bash
# ab-lob.sh: FLAMEGRAPH round 201 (Mike, 26 November: "start round 201
# with the tcp_limit_output_bytes 128K A/B").  Framed READ passes (round
# 186's frame.sh: the server's memory and cache fills, the sockets'
# queues, the drives' depth) in turns with net.ipv4.tcp_limit_output_bytes
# at the settled 256 KiB (A: t2-r1727, r1729) and 128 KiB (B, EXP_TCP_LOB:
# t2-r1728, r1730), the client's RX rings at the settled 256; beside each,
# 5 s of the client's memory, the ring CPUs and nfsd's busy, and the
# server's TCP retransmissions.  settled.sh apply puts 256 KiB back after
# each B pass.
set -u
X=/home/serviceadmin/snitm/kernel/linux/NFSD_TCP_WRITE_ZEROCOPY/xeu-rig; cd "$X" || exit 1
. ./common.sh > /dev/null 2>&1
say() { echo "$(date +%T) $*"; }
for n in 1727 1728 1729 1730; do [ -e $L/t2-r$n ] && { say "t2-r$n exists"; exit 1; }; done
[ "$(cat /sys/kernel/kexec_crash_loaded)" = 1 ] || { say "kdump not armed"; exit 1; }
[ "$(ss -Htn state established '( sport = :2049 )' | wc -l)" = 0 ] || { say "a client is connected"; exit 1; }
[ "$(cat /sys/module/sunrpc/srcversion)" = EF5C4F276ACB7ADF5A4CCA3 ] || { say "sunrpc is not EF5C"; exit 1; }
./settled.sh audit rest 2>&1 | tail -1 | grep -q 'the settled setting' || { say "not settled"; exit 1; }
trap 'env -u EXP_TCP_LOB ./settled.sh apply > /dev/null 2>&1; say "on exit: $(./settled.sh audit rest 2>&1 | tail -1), tcp_limit_output_bytes $(sysctl -n net.ipv4.tcp_limit_output_bytes)"' EXIT
retrans() { nstat -az TcpRetransSegs | awk '$1 == "TcpRetransSegs" {print $2}'; }
for r in 1727:A:262144 1728:B:131072 1729:A:262144 1730:B:131072; do
	IFS=: read -r n s lob <<< "$r"
	O=$L/t2-r$n
	say "t2-r$n $s: tcp_limit_output_bytes $lob"
	(
		for i in $(seq 3000); do [ -f $O/run/wire-sec.tsv ] && [ $(wc -l < $O/run/wire-sec.tsv) -ge 20 ] && break; sleep 0.2; done
		sysctl -n net.ipv4.tcp_limit_output_bytes > $O/lob-during.txt
		$SSHC "perf stat -a -x, -e uncore_imc/cas_count_read/,uncore_imc/cas_count_write/ -- sleep 5 2>&1" > $O/cli-mem.txt
	) &
	t0=$(retrans)
	if [ $s = B ]; then
		EXP_TCP_LOB=$lob ../FLAMEGRAPH/186-read-pass-profile/frame.sh $n > $L/ab-lob-$n.out 2>&1
	else
		../FLAMEGRAPH/186-read-pass-profile/frame.sh $n > $L/ab-lob-$n.out 2>&1
	fi
	wait
	t1=$(retrans)
	say "t2-r$n $s: $(grep 'check:' $L/ab-lob-$n.out | sed 's/.*check: //')"
	say "t2-r$n $s: $(grep ' DMA ' $L/ab-lob-$n.out | sed 's/^t2-r[0-9]*: //')"
	say "t2-r$n $s: client memory $(awk -F, '/cas_count_read/ {r = $1} /cas_count_write/ {w = $1} END {printf "reads %.1f, writes %.1f GB/s", r * 1.048576 / 5 / 1000, w * 1.048576 / 5 / 1000}' $O/cli-mem.txt) | $(grep -E '^server CPUs busy' $O/run/summary.txt) | server retransmits $((t1 - t0)) | tcp_limit_output_bytes during the load $(cat $O/lob-during.txt)"
	[ $s = B ] && env -u EXP_TCP_LOB ./settled.sh apply 2>&1 | tail -1 | sed "s/^/$(date +%T) t2-r$n settled again: /"
done
say "after: $(./settled.sh audit rest 2>&1 | tail -1)"
say "ab-lob all done"
