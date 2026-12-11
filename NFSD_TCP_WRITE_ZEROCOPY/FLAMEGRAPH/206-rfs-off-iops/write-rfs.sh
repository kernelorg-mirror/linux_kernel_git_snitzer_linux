#!/bin/bash
# write-rfs.sh: FLAMEGRAPH round 206, step 3 (Mike, 27 November: "yes,
# run the WRITE pass with RFS off").  AGENTS.md's WRITE pass
# (write-check.sh, 77.6 GB/s or more) with RFS off (EXP_RFS=0), t2-r1771,
# once more (t2-r1772) only if it reads under the mark; the flow table is
# read during the load, with the server's retransmits beside it.
# settled.sh apply without EXP_RFS puts RFS back after it and on any exit.
set -u
X=/home/serviceadmin/snitm/kernel/linux/NFSD_TCP_WRITE_ZEROCOPY/xeu-rig; cd "$X" || exit 1
. ./common.sh > /dev/null 2>&1
say() { echo "$(date +%T) $*"; }
for n in 1771 1772; do [ -e $L/t2-r$n ] && { say "t2-r$n exists"; exit 1; }; done
[ "$(cat /sys/kernel/kexec_crash_loaded)" = 1 ] || { say "kdump not armed"; exit 1; }
[ "$(ss -Htn state established '( sport = :2049 )' | wc -l)" = 0 ] || { say "a client is connected"; exit 1; }
./settled.sh audit rest 2>&1 | tail -1 | grep -q 'the settled setting' || { say "not settled"; exit 1; }
trap 'env -u EXP_RFS ./settled.sh apply > /dev/null 2>&1; say "on exit: $(./settled.sh audit rest 2>&1 | tail -1), rps_sock_flow_entries $(cat /proc/sys/net/core/rps_sock_flow_entries)"' EXIT
retrans() { nstat -az TcpRetransSegs | awk '$1 == "TcpRetransSegs" {print $2}'; }
for n in 1771 1772; do
	O=$L/t2-r$n
	say "t2-r$n: WRITE pass, RFS off"
	( for i in $(seq 3000); do [ -f $O/run/wire-sec.tsv ] && [ $(wc -l < $O/run/wire-sec.tsv) -ge 8 ] && break; sleep 0.2; done
	  cat /proc/sys/net/core/rps_sock_flow_entries > $O/rfs-during.txt ) &
	t0=$(retrans)
	EXP_RFS=0 ./write-check.sh $n > $L/write-rfs-$n.out 2>&1
	wait
	t1=$(retrans)
	c=$(grep 'check:' $L/write-rfs-$n.out | sed 's/.*check: //')
	say "t2-r$n: $c | $(grep -E '^server CPUs busy' $O/run/summary.txt 2>/dev/null) | server retransmits $((t1 - t0)) | flow table during the load $(cat $O/rfs-during.txt 2>/dev/null)"
	grep -h 'stepped down' $O/run/drives.txt 2>/dev/null | head -1 | sed "s/^/$(date +%T) t2-r$n drives: /"
	gb=$(echo "$c" | grep -oE 'total [0-9.]+' | grep -oE '[0-9.]+')
	awk -v g="${gb:-0}" 'BEGIN {exit !(g >= 77.6)}' && break
	say "t2-r$n under 77.6: once more"
done
say "write-rfs all done"
