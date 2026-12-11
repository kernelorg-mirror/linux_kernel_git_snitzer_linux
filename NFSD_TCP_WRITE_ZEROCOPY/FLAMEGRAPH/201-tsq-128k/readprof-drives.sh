#!/bin/bash
# readprof-drives.sh: FLAMEGRAPH round 201, step 5 (Mike, 26 November:
# "Then run another profile for READ to see what the new limit is closer
# to the drives"), on the settled setting with the send bound at 1.25
# MiB, tcp_limit_output_bytes 128 KiB and the client's RX rings at 256.
# Three read-check.sh passes at RUNTIME=55, each measured on its own:
# - t2-r1741: the server's samples charged to stages (round 160's
#   stages.awk), as round 200's t2-r1724;
# - t2-r1742: round 186's frame.sh, and beside it every drive's iostat
#   -x each second for 10 s from the load's 20th second, and 8 s of the
#   mesh (memory requests, system cache misses, fills and evictions, the
#   PCIe nodes' read and write beats) from its 30th, after frame.sh's
#   own 5 s;
# - t2-r1743: d2c.bt for 8 s from the load's 25th second, each READ
#   command's time on the drive and its depth at issue.
set -u
X=/home/serviceadmin/snitm/kernel/linux/NFSD_TCP_WRITE_ZEROCOPY/xeu-rig; cd "$X" || exit 1
. ./common.sh > /dev/null 2>&1
D=$(cd ../FLAMEGRAPH/201-tsq-128k && pwd); FG=${FG:-/opt/FlameGraph}
say() { echo "$(date +%T) $*"; }
for n in 1741 1742 1743; do [ -e $L/t2-r$n ] && { say "t2-r$n exists"; exit 1; }; done
[ "$(cat /sys/kernel/kexec_crash_loaded)" = 1 ] || { say "kdump not armed"; exit 1; }
[ "$(ss -Htn state established '( sport = :2049 )' | wc -l)" = 0 ] || { say "a client is connected"; exit 1; }
[ "$(cat /sys/module/sunrpc/srcversion)" = EF5C4F276ACB7ADF5A4CCA3 ] || { say "sunrpc is not EF5C"; exit 1; }
./settled.sh audit rest 2>&1 | tail -1 | grep -q 'the settled setting' || { say "not settled"; exit 1; }
say "bound $(cat /sys/module/sunrpc/parameters/svc_rtc_send_max), tcp_limit_output_bytes $(sysctl -n net.ipv4.tcp_limit_output_bytes)"
sum() { grep -E '^drives of|^server CPUs busy|^client CPUs busy' $L/t2-r$1/run/summary.txt 2>/dev/null | tr '\n' ' '; }
at() { for i in $(seq 3000); do [ -f $L/t2-r$1/run/wire-sec.tsv ] && [ $(wc -l < $L/t2-r$1/run/wire-sec.tsv) -ge $2 ] && return 0; sleep 0.2; done; return 1; }

n=1741 O=$L/t2-r1741 P=/dev/shm/zc-s201-1741.data
say "t2-r$n: READ pass, the server profiled"
mkdir -p $O
reads() { awk '/^proc3 /{print $9}' /proc/net/rpc/nfsd; }
(
	at $n 25
	perf record -q -N -a -g -e cycles -F 999 -o $P -- sleep 8 > /dev/null 2>&1 & ppid=$!
	sleep 0.5; r0=$(reads); t0=$(date +%s.%N); sleep 8; r1=$(reads); t1=$(date +%s.%N)
	wait $ppid
	echo "reads $((r1 - r0)) seconds $(echo "$t1 - $t0" | bc)" > $O/prof-window.txt
) &
RUNTIME=55 ./read-check.sh $n | grep 'check:'
wait
R=$(awk '{print $2}' $O/prof-window.txt)
perf script --kallsyms=/proc/kallsyms -i $P -F comm,cpu,ip,sym 2>/dev/null | awk -v reads=$R -v hz=999 -v out=$O -f ../FLAMEGRAPH/160-read-cost/stages.awk > $O/stages.txt
for g in nfsd rings; do
	[ -s $O/$g.folded ] && $FG/flamegraph.pl --title "t2-r$n $g CPUs, READ pass" $O/$g.folded > $O/$g.svg 2>/dev/null
done
say "t2-r$n $(cat $O/prof-window.txt) | $(sum $n)"

n=1742 O=$L/t2-r1742
say "t2-r$n: READ pass, framed, with the drives' iostat and the mesh"
E=arm_cmn/hnf_mc_reqs/,arm_cmn/hnf_cache_miss/,arm_cmn/hnf_cache_fill/,arm_cmn/hnf_slc_eviction/
for s in 0 1 2; do E=$E,arm_cmn/rnid_s${s}_rdata_beats/,arm_cmn/rnid_s${s}_wdata_beats/; done
( at $n 20 && iostat -x -y 1 10 $(for d in 0 1 2 3 4 5 6 7; do echo -n "nvme${d}n1 "; done) > $O/iostat.txt ) &
( at $n 30 && perf stat -a -x, -e $E -o $O/mesh.txt -- sleep 8 ) &
../FLAMEGRAPH/186-read-pass-profile/frame.sh $n 2>&1 | grep -E 'check:| DMA '
wait
awk -F, '$3 ~ /arm_cmn/ {e=$3; gsub(/arm_cmn\/|\//, "", e); printf "%-26s %8.1f GB/s at 64 B\n", e, $1*64/8e9}' $O/mesh.txt > $O/mesh-rates.txt
cat $O/mesh-rates.txt
awk '$1 ~ /^nvme[0-7]n1$/ {for (i = 1; i <= NF; i++) if (h[i] != "") v[$1, h[i]] += $i; n[$1]++} /^Device/ {for (i = 1; i <= NF; i++) h[i] = $i} END {for (d in n) printf "%s r/s %.0f rMB/s %.0f r_await %.3f ms rareq-sz %.0f KiB aqu-sz %.1f util %.1f%%\n", d, v[d, "r/s"] / n[d], v[d, "rMB/s"] / n[d], v[d, "r_await"] / n[d], v[d, "rareq-sz"] / n[d], v[d, "aqu-sz"] / n[d], v[d, "%util"] / n[d]}' $O/iostat.txt | sort | tee $O/iostat-mean.txt
say "t2-r$n $(sum $n)"

n=1743 O=$L/t2-r1743
say "t2-r$n: READ pass, each command's time on the drive"
mkdir -p $O
( at $n 25 && bpftrace -e "$(cat $D/d2c.bt) interval:s:8 { exit(); }" > $O/d2c.txt 2>&1 ) &
RUNTIME=55 ./read-check.sh $n | grep 'check:'
wait
grep -E '^@d2c:|^@d2c_by_dev' -A0 $O/d2c.txt
say "t2-r$n $(sum $n)"
say "after: $(./settled.sh audit rest 2>&1 | tail -1)"
say "readprof-drives all done"
