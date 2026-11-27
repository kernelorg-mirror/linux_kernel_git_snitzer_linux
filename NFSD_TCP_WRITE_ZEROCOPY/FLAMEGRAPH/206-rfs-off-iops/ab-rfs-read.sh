#!/bin/bash
# ab-rfs-read.sh: FLAMEGRAPH round 206, step 2 (Mike, 27 November: "yes,
# run the READ pairs with RFS off").  RFS was settled for READ bandwidth
# (round 105); whether RFS off goes into settled.sh or only into
# settled-iops.sh (Mike: "RFS off could be an IOPS only settled-iops.sh
# setting if READ bandwidth suffers") is these passes'.  Round 186's
# framed READ pass (frame.sh), in turns: A, RFS 32768 as settled
# (t2-r1767, r1769); B, RFS off (EXP_RFS=0: t2-r1768, r1770).
# settled.sh apply without EXP_RFS puts RFS back after each B pass and on
# any exit; the flow table in force is read back during each load, and
# beside each: the client's memory (as round 201), the server's CPUs and
# retransmits.
set -u
X=/home/serviceadmin/snitm/kernel/linux/NFSD_TCP_WRITE_ZEROCOPY/xeu-rig; cd "$X" || exit 1
. ./common.sh > /dev/null 2>&1
say() { echo "$(date +%T) $*"; }
for n in 1767 1768 1769 1770; do [ -e $L/t2-r$n ] && { say "t2-r$n exists"; exit 1; }; done
[ "$(cat /sys/kernel/kexec_crash_loaded)" = 1 ] || { say "kdump not armed"; exit 1; }
[ "$(ss -Htn state established '( sport = :2049 )' | wc -l)" = 0 ] || { say "a client is connected"; exit 1; }
[ "$(cat /sys/module/sunrpc/srcversion)" = EF5C4F276ACB7ADF5A4CCA3 ] || { say "sunrpc is not EF5C"; exit 1; }
./settled.sh audit rest 2>&1 | tail -1 | grep -q 'the settled setting' || { say "not settled"; exit 1; }
trap 'env -u EXP_RFS ./settled.sh apply > /dev/null 2>&1; say "on exit: $(./settled.sh audit rest 2>&1 | tail -1), rps_sock_flow_entries $(cat /proc/sys/net/core/rps_sock_flow_entries)"' EXIT
retrans() { nstat -az TcpRetransSegs | awk '$1 == "TcpRetransSegs" {print $2}'; }
for r in 1767:A 1768:B 1769:A 1770:B; do
	IFS=: read -r n s <<< "$r"
	O=$L/t2-r$n
	say "t2-r$n $s: start"
	(
		for i in $(seq 3000); do [ -f $O/run/wire-sec.tsv ] && [ $(wc -l < $O/run/wire-sec.tsv) -ge 20 ] && break; sleep 0.2; done
		cat /proc/sys/net/core/rps_sock_flow_entries > $O/rfs-during.txt
		$SSHC "perf stat -a -x, -e uncore_imc/cas_count_read/,uncore_imc/cas_count_write/ -- sleep 5 2>&1" > $O/cli-mem.txt
	) &
	t0=$(retrans)
	if [ $s = B ]; then
		EXP_RFS=0 ../FLAMEGRAPH/186-read-pass-profile/frame.sh $n > $L/ab-rfs-read-$n.out 2>&1
	else
		../FLAMEGRAPH/186-read-pass-profile/frame.sh $n > $L/ab-rfs-read-$n.out 2>&1
	fi
	wait
	t1=$(retrans)
	say "t2-r$n $s: $(grep 'check:' $L/ab-rfs-read-$n.out | sed 's/.*check: //')"
	say "t2-r$n $s: $(grep ' DMA ' $L/ab-rfs-read-$n.out | sed 's/^t2-r[0-9]*: //')"
	say "t2-r$n $s: client memory $(awk -F, '/cas_count_read/ {r = $1} /cas_count_write/ {w = $1} END {printf "reads %.1f, writes %.1f GB/s", r * 1.048576 / 5 / 1000, w * 1.048576 / 5 / 1000}' $O/cli-mem.txt) | $(grep -E '^server CPUs busy' $O/run/summary.txt) | server retransmits $((t1 - t0)) | flow table during the load $(cat $O/rfs-during.txt)"
	[ $s = B ] && env -u EXP_RFS ./settled.sh apply 2>&1 | tail -1 | sed "s/^/$(date +%T) t2-r$n settled again: /"
done
say "after: $(./settled.sh audit rest 2>&1 | tail -1)"
say "ab-rfs-read all done"
