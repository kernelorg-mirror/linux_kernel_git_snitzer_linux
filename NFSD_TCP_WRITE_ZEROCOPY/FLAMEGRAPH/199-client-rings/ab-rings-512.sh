#!/bin/bash
# ab-rings-512.sh: FLAMEGRAPH round 199, step 3 (Mike, 26 November: "try
# rx 512 too after this A/B finishes, but 256 is a solid advance to
# reduce client CPU and leverage the cache more").  ab-rings.sh's READ
# passes and figures with the client's RX rings at 512 (C, t2-r1714 and
# r1716) and 256 (B, t2-r1715 and r1717) in turns; 1024 again at the
# end, or on any exit.
set -u
X=/home/serviceadmin/snitm/kernel/linux/NFSD_TCP_WRITE_ZEROCOPY/xeu-rig; cd "$X" || exit 1
. ./common.sh > /dev/null 2>&1
say() { echo "$(date +%T) $*"; }
for n in 1714 1715 1716 1717; do [ -e $L/t2-r$n ] && { say "t2-r$n exists"; exit 1; }; done
[ "$(cat /sys/kernel/kexec_crash_loaded)" = 1 ] || { say "kdump not armed"; exit 1; }
[ "$(ss -Htn state established '( sport = :2049 )' | wc -l)" = 0 ] || { say "a client is connected"; exit 1; }
[ "$(cat /sys/module/sunrpc/srcversion)" = EF5C4F276ACB7ADF5A4CCA3 ] || { say "sunrpc is not EF5C"; exit 1; }
./settled.sh audit rest 2>&1 | tail -1 | grep -q 'the settled setting' || { say "not settled"; exit 1; }
rings() {
	$SSHC "for d in ens3np0 ens6np0; do [ \$(ethtool -g \$d | awk '/^RX:/ {v = \$2} END {print v}') = $1 ] || ethtool -G \$d rx $1; done; sleep 3; for d in ens3np0 ens6np0; do ethtool -g \$d | awk -v d=\$d '/^RX:/ {v = \$2} END {printf \"%s rx %s \", d, v}'; done"
	for ip in ${CLIP[a]} ${CLIP[b]}; do ping -c 3 -W 2 $ip > /dev/null || { echo "no answer from $ip"; return 1; }; done
}
trap 'say "back to 1024: $(rings 1024)"' EXIT
cdrops() { $SSHC "for d in ens3np0 ens6np0; do ethtool -S \$d | awk '/ rx_out_of_buffer:| rx_discards_phy:/ {s += \$2} END {print s + 0}'; done" | awk '{s += $1} END {print s}'; }
retrans() { nstat -az TcpRetransSegs | awk '$1 == "TcpRetransSegs" {print $2}'; }
for r in 1714:C:512 1715:B:256 1716:C:512 1717:B:256; do
	IFS=: read -r n s e <<< "$r"
	O=$L/t2-r$n
	out=$(rings $e) || { say "t2-r$n $s: $out"; exit 1; }
	say "t2-r$n $s: $out"
	mkdir -p $O
	(
		W=$O/run/wire-sec.tsv
		for i in $(seq 3000); do [ -f $W ] && [ $(wc -l < $W) -ge 20 ] && break; sleep 0.2; done
		$SSHC "perf stat -a -x, -e uncore_imc/cas_count_read/,uncore_imc/cas_count_write/ -- sleep 5 2>&1" > $O/cli-mem.txt
	) &
	d0=$(cdrops); t0=$(retrans)
	./read-check.sh $n | grep 'check:'
	wait
	d1=$(cdrops); t1=$(retrans)
	gb=$(grep -m1 '^total' $O/run.log | grep -oE '[0-9.]+' | head -1)
	busy=$(grep -oE 'client CPUs busy: [0-9]+' $O/run/summary.txt | grep -oE '[0-9]+$')
	mem=$(awk -F, '/cas_count/ {s += $1} END {printf "%.1f", s * 1.048576 / 5 / 1000}' $O/cli-mem.txt)
	say "t2-r$n $s: rx $e | $gb GB/s | client $busy% busy, $(awk -v b=$busy -v g=$gb 'BEGIN {printf "%.1f", b / 100 * 48 / (g * 1e9 / 262144) * 1e6}') us a READ | client memory $mem GB/s, $(awk -v m=$mem -v g=$gb 'BEGIN {printf "%.2f", m / g}') a byte | client drops $((d1 - d0)) | server retransmits $((t1 - t0))"
done
say "after: $(./settled.sh audit rest 2>&1 | tail -1)"
say "ab-rings-512 all done"
