#!/bin/bash
# depth-fio.sh: FLAMEGRAPH round 201, step 6: what a drive reads alone at
# the depth NFS gives it.  t2-r1742 had each drive 12.3 to 15.3 deep at
# 10.2 GB/s and 0.31 to 0.39 ms a 256 KiB read; round 104's contrast-c1
# read 13 GB/s a drive at 64 commands (1 MiB, 16 deep).  Local fio on all
# eight drives at once (round 104's contrast.sh job: libaio, direct, one
# reader a drive, the READ pass's own f-* files, read only), 256 KiB
# reads at iodepth 8, 14, 32 and 64 in turn, 3 s of ramp and 15 s each;
# beside each, every drive's iostat -x for 8 s from its 6th second and 5
# s of the mesh's memory requests.  No NFS client may be connected.
set -u
O=/var/tmp/zc-run-logs/depth-fio-201; mkdir -p $O
say() { echo "$(date +%T) $*"; }
[ "$(ss -tnH state established '( sport = :2049 )' | wc -l)" = 0 ] || { say "an NFS client is connected"; exit 1; }
J=""
for d in 0 1 2 3 4 5 6 7; do
	f=$(cd /hs/nvme$d/zcbudget && ls f-* | tr '\n' ':' | sed 's/:$//')
	[ -n "$f" ] || { say "no f-* files on /hs/nvme$d"; exit 1; }
	J="$J --name=d$d --directory=/hs/nvme$d/zcbudget --filename=$f"
done
for q in 8 14 32 64; do
	fio --ioengine=libaio --direct=1 --rw=read --bs=256k --numjobs=1 --iodepth=$q \
		--time_based --ramp_time=3 --runtime=15 --output-format=json --output=$O/fio-q$q.json $J > /dev/null 2>&1 &
	fp=$!
	sleep 6
	iostat -x -y 1 8 $(for d in 0 1 2 3 4 5 6 7; do echo -n "nvme${d}n1 "; done) > $O/iostat-q$q.txt &
	perf stat -a -x, -e arm_cmn/hnf_mc_reqs/ -o $O/mem-q$q.txt -- sleep 5
	wait
	drv=$(python3 -I -c "import json; j=json.load(open('$O/fio-q$q.json'))['jobs']; print('%.2f GB/s, each %.2f to %.2f' % (sum(x['read']['bw_bytes'] for x in j)/1e9, min(x['read']['bw_bytes'] for x in j)/1e9, max(x['read']['bw_bytes'] for x in j)/1e9))")
	io=$(awk '/^Device/ {for (i = 1; i <= NF; i++) h[i] = $i} $1 ~ /^nvme[0-7]n1$/ {for (i = 1; i <= NF; i++) v[h[i]] += $i; n++} END {printf "aqu-sz %.1f, r_await %.3f ms, util %.1f%%", v["aqu-sz"] / n, v["r_await"] / n, v["%util"] / n}' $O/iostat-q$q.txt)
	mem=$(awk -F, '/hnf_mc_reqs/ {printf "%.1f", $1 * 64 / 5e9}' $O/mem-q$q.txt)
	say "iodepth $q: drives $drv | $io | memory $mem GB/s" | tee -a $O/summary.txt
	sleep 5
done
say "depth-fio all done"
