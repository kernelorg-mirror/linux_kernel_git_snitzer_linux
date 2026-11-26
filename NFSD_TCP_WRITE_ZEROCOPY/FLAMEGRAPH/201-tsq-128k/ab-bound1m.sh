#!/bin/bash
# ab-bound1m.sh: FLAMEGRAPH round 201, step 7 (Mike, 26 November: "run
# the 1 MiB send bound A/B").  ab-bound.sh's framed READ passes in turns
# at the settled setting (128 KiB below TCP, the client's RX rings at
# 256): A, the settled bound of 1.25 MiB a connection (t2-r1744, r1746);
# B, 1 MiB (EXP_RTC_SEND_MAX=1048576: t2-r1745, r1747).  settled.sh apply
# puts 1.25 MiB back after each B pass and on any exit; the bound in
# force is read back during each load.
set -u
X=/home/serviceadmin/snitm/kernel/linux/NFSD_TCP_WRITE_ZEROCOPY/xeu-rig; cd "$X" || exit 1
. ./common.sh > /dev/null 2>&1
say() { echo "$(date +%T) $*"; }
for n in 1744 1745 1746 1747; do [ -e $L/t2-r$n ] && { say "t2-r$n exists"; exit 1; }; done
[ "$(cat /sys/kernel/kexec_crash_loaded)" = 1 ] || { say "kdump not armed"; exit 1; }
[ "$(ss -Htn state established '( sport = :2049 )' | wc -l)" = 0 ] || { say "a client is connected"; exit 1; }
[ "$(cat /sys/module/sunrpc/srcversion)" = EF5C4F276ACB7ADF5A4CCA3 ] || { say "sunrpc is not EF5C"; exit 1; }
./settled.sh audit rest 2>&1 | tail -1 | grep -q 'the settled setting' || { say "not settled"; exit 1; }
trap 'env -u EXP_RTC_SEND_MAX ./settled.sh apply > /dev/null 2>&1; say "on exit: $(./settled.sh audit rest 2>&1 | tail -1), svc_rtc_send_max $(cat /sys/module/sunrpc/parameters/svc_rtc_send_max)"' EXIT
retrans() { nstat -az TcpRetransSegs | awk '$1 == "TcpRetransSegs" {print $2}'; }
for r in 1744:A:1310720 1745:B:1048576 1746:A:1310720 1747:B:1048576; do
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
		EXP_RTC_SEND_MAX=$bnd ../FLAMEGRAPH/186-read-pass-profile/frame.sh $n > $L/ab-bound1m-$n.out 2>&1
	else
		../FLAMEGRAPH/186-read-pass-profile/frame.sh $n > $L/ab-bound1m-$n.out 2>&1
	fi
	wait
	t1=$(retrans)
	say "t2-r$n $s: $(grep 'check:' $L/ab-bound1m-$n.out | sed 's/.*check: //')"
	say "t2-r$n $s: $(grep ' DMA ' $L/ab-bound1m-$n.out | sed 's/^t2-r[0-9]*: //')"
	say "t2-r$n $s: client memory $(awk -F, '/cas_count_read/ {r = $1} /cas_count_write/ {w = $1} END {printf "reads %.1f, writes %.1f GB/s", r * 1.048576 / 5 / 1000, w * 1.048576 / 5 / 1000}' $O/cli-mem.txt) | $(grep -E '^server CPUs busy' $O/run/summary.txt) | server retransmits $((t1 - t0)) | svc_rtc_send_max during the load $(cat $O/bound-during.txt)"
	[ $s = B ] && env -u EXP_RTC_SEND_MAX ./settled.sh apply 2>&1 | tail -1 | sed "s/^/$(date +%T) t2-r$n settled again: /"
done
say "after: $(./settled.sh audit rest 2>&1 | tail -1)"
say "ab-bound1m all done"
