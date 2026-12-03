#!/bin/bash
# iops-time.sh <n>: FLAMEGRAPH round 203 (Mike, 26 November: "run an
# IOPS run that records r_await and nfsd time per port").  One IOPS run
# at the settled setting (settled-iops.sh run nfs4k.sh <n>:96, as every
# IOPS run since round 184), and beside it:
# - every drive's iostat -x each second from the load's 3rd second to its
#   24th (the load is WARM=5 RUNTIME=20): r_await and aqu-sz, untraced
#   (seconds 3 to 18) and with the trace on (19 to 24);
# - port-time.bt from the load's 19th second for 5 s, after nfs4k.sh's
#   mpstat (8 to 18): each READ's decode, I/O and reply on the server,
#   by the server address its connection is on (one an export, so one a
#   drive, with SRV_ALIAS=1).
# The trace costs the rate in its 5 s of fio's 20: fio's figure is not
# a clean IOPS figure, the per-second wire is.
set -u
n=${1:?iops-time.sh <n>}
X=/home/serviceadmin/snitm/kernel/linux/NFSD_TCP_WRITE_ZEROCOPY/xeu-rig; cd "$X" || exit 1
. ./common.sh > /dev/null 2>&1
H=$(cd ../FLAMEGRAPH/203-iops-spread && pwd)
say() { echo "$(date +%T) $*"; }
O=$L/t2-r$n
[ -e $O ] && { say "t2-r$n exists"; exit 1; }
[ "$(cat /sys/kernel/kexec_crash_loaded)" = 1 ] || { say "kdump not armed"; exit 1; }
[ "$(ss -Htn state established '( sport = :2049 )' | wc -l)" = 0 ] || { say "a client is connected"; exit 1; }
[ "$(cat /sys/module/sunrpc/srcversion)" = EF5C4F276ACB7ADF5A4CCA3 ] || { say "sunrpc is not EF5C"; exit 1; }
./settled.sh audit rest 2>&1 | tail -1 | grep -q 'the settled setting' || { say "not settled"; exit 1; }
(
	W=$O/run/wire-sec.tsv
	for i in $(seq 3000); do [ -f $W ] && [ $(wc -l < $W) -ge 3 ] && break; sleep 0.2; done
	iostat -x -y 1 22 nvme0n1 nvme1n1 nvme2n1 nvme3n1 nvme4n1 nvme5n1 nvme6n1 nvme7n1 > $O/iostat.txt 2>&1 &
	for i in $(seq 3000); do [ $(wc -l < $W) -ge 19 ] && break; sleep 0.2; done
	bpftrace -e "$(cat $H/port-time.bt) interval:s:5 { exit(); }" > $O/port-time.txt 2>&1
	wait
) &
./settled-iops.sh run ../FLAMEGRAPH/108-4k-randread/nfs4k.sh $n:96 > $O.iops.out 2>&1
wait
grep -h 'mounted from' $O/run/geometry.txt $O/geometry.txt 2>/dev/null | sort -u | tr '\n' ';' | sed "s/^/$(date +%T) t2-r$n /"; echo
grep -E '^ *read: .*k IOPS' $O/run.log | sed "s/^/$(date +%T) t2-r$n /"
say "t2-r$n: $(tail -1 $O.iops.out)"
awk 'NR > 1 {printf "%.2f ", $3 + $4}' $O/run/wire-sec.tsv | sed "s/^/$(date +%T) t2-r$n wire a second (calls in, GB\/s): /"; echo
awk '/^Device/ {s++; for (i = 1; i <= NF; i++) h[i] = $i; next}
	$1 ~ /^nvme[0-7]n1$/ {k = (s <= 16) ? "u" : "t"; d = $1; for (i = 1; i <= NF; i++) {if (h[i] == "r_await") ra[k, d] += $i; if (h[i] == "aqu-sz") q[k, d] += $i; if (h[i] == "r/s") r[k, d] += $i}; c[k, d]++}
	END {for (j = 0; j < 8; j++) {d = "nvme" j "n1"; printf "%s untraced: %.0f k r/s, r_await %.3f ms, aqu-sz %.1f | traced: %.0f k r/s, r_await %.3f ms, aqu-sz %.1f\n", d, r["u", d] / c["u", d] / 1000, ra["u", d] / c["u", d], q["u", d] / c["u", d], r["t", d] / c["t", d] / 1000, ra["t", d] / c["t", d], q["t", d] / c["t", d]}}' $O/iostat.txt | sed "s/^/$(date +%T) t2-r$n /"
awk '/^@(n|decode_ns|io_ns|reply_ns)\[/ {k = $1; sub(/\[.*/, "", k); a = $1; sub(/^[^[]*\[/, "", a); sub(/\]:$/, "", a); v[a, k] = $2; ad[a] = 1}
	END {for (a in ad) printf "%s: READs %.0f k/s, decode %.1f us, io %.1f us, reply %.1f us\n", a, v[a, "@n"] / 5000, v[a, "@decode_ns"] / 1000, v[a, "@io_ns"] / 1000, v[a, "@reply_ns"] / 1000}' $O/port-time.txt | sort | sed "s/^/$(date +%T) t2-r$n server address /"
say "on exit: $(./settled.sh audit rest 2>&1 | tail -1)"
say "iops-time all done"
