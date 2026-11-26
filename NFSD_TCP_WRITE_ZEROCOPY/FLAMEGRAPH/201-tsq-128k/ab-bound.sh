#!/bin/bash
# ab-bound.sh: FLAMEGRAPH round 201, step 3 (Mike, 26 November:
# "continue 201 with A/B for: Lower the send bound, svc_rtc_send_max,
# from 1.5 MiB per connection to 1.25 MiB").  ab-lob.sh's framed READ
# passes in turns, tcp_limit_output_bytes at the settled 128 KiB and the
# client's RX rings at 256: A, the settled bound of 1.5 MiB a connection
# (t2-r1734, r1736); B, 1.25 MiB (EXP_RTC_SEND_MAX=1310720: t2-r1735,
# r1737).  settled.sh apply puts 1.5 MiB back after each B pass and on
# any exit; the bound in force is read back during each load.
set -u
X=/home/serviceadmin/snitm/kernel/linux/NFSD_TCP_WRITE_ZEROCOPY/xeu-rig; cd "$X" || exit 1
. ./common.sh > /dev/null 2>&1
say() { echo "$(date +%T) $*"; }
for n in 1734 1735 1736 1737; do [ -e $L/t2-r$n ] && { say "t2-r$n exists"; exit 1; }; done
[ "$(cat /sys/kernel/kexec_crash_loaded)" = 1 ] || { say "kdump not armed"; exit 1; }
[ "$(ss -Htn state established '( sport = :2049 )' | wc -l)" = 0 ] || { say "a client is connected"; exit 1; }
[ "$(cat /sys/module/sunrpc/srcversion)" = EF5C4F276ACB7ADF5A4CCA3 ] || { say "sunrpc is not EF5C"; exit 1; }
./settled.sh audit rest 2>&1 | tail -1 | grep -q 'the settled setting' || { say "not settled"; exit 1; }
trap 'env -u EXP_RTC_SEND_MAX ./settled.sh apply > /dev/null 2>&1; say "on exit: $(./settled.sh audit rest 2>&1 | tail -1), svc_rtc_send_max $(cat /sys/module/sunrpc/parameters/svc_rtc_send_max)"' EXIT
retrans() { nstat -az TcpRetransSegs | awk '$1 == "TcpRetransSegs" {print $2}'; }
for r in 1734:A:1572864 1735:B:1310720 1736:A:1572864 1737:B:1310720; do
	IFS=: read -r n s bnd <<< "$r"
	O=$L/t2-r$n
	say "t2-r$n $s: svc_rtc_send_max $bnd"
	(
		for i in $(seq 3000); do [ -f $O/run/wire-sec.tsv ] && [ $(wc -l < $O/run/wire-sec.tsv) -ge 20 ] && break; sleep 0.2; done
		cat /sys/module/sunrpc/parameters/svc_rtc_send_max > $O/bound-during.txt
		$SSHC "perf stat -a -x, -e uncore_imc/cas_count_read/,uncore_imc/cas_count_write/ -- sleep 5 2>&1" > $O/cli-mem.txt
	) &
	t0=$(retrans)
	if [ $s = B ]; then
		EXP_RTC_SEND_MAX=$bnd ../FLAMEGRAPH/186-read-pass-profile/frame.sh $n > $L/ab-bound-$n.out 2>&1
	else
		../FLAMEGRAPH/186-read-pass-profile/frame.sh $n > $L/ab-bound-$n.out 2>&1
	fi
	wait
	t1=$(retrans)
	say "t2-r$n $s: $(grep 'check:' $L/ab-bound-$n.out | sed 's/.*check: //')"
	say "t2-r$n $s: $(grep ' DMA ' $L/ab-bound-$n.out | sed 's/^t2-r[0-9]*: //')"
	say "t2-r$n $s: client memory $(awk -F, '/cas_count_read/ {r = $1} /cas_count_write/ {w = $1} END {printf "reads %.1f, writes %.1f GB/s", r * 1.048576 / 5 / 1000, w * 1.048576 / 5 / 1000}' $O/cli-mem.txt) | $(grep -E '^server CPUs busy' $O/run/summary.txt) | server retransmits $((t1 - t0)) | svc_rtc_send_max during the load $(cat $O/bound-during.txt)"
	[ $s = B ] && env -u EXP_RTC_SEND_MAX ./settled.sh apply 2>&1 | tail -1 | sed "s/^/$(date +%T) t2-r$n settled again: /"
done
say "after: $(./settled.sh audit rest 2>&1 | tail -1)"
say "ab-bound all done"
