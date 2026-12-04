#!/bin/bash
# iops-local.sh: FLAMEGRAPH round 177, each data drive alone with local
# fio, its read latency against reads in flight (Mike, 22 November: "yes,
# run the per-drive local fio sweep").  Over NFS a drive is in one of two
# states, 55 us with about 20 reads in flight or 138 us with 60 to 68,
# and nvme3 and nvme7 have only been seen in the first.  The depth at a
# drive is not set by anything: it is what the server has handed it.
# This gives every drive the same depths, to see whether nvme3 and nvme7
# answer as the others do when given them.
#
# For each drive in turn and each total depth Q (16 24 32 48 64 96 128),
# one fio run on tardis2 itself, no client connected: 4 jobs at Q/4,
# reading the drive's kept f-* files (those the NFS runs read), 4 KiB
# random reads, O_DIRECT, io_uring with registered buffers and files,
# ramp 2 s and 8 s counted.  Beside fio's figures, the drive's
# /proc/diskstats from the counted window's second 1 to 7: reads a
# second, mean read time (ms reading / reads) and mean in flight
# (weighted ms in queue / ms), as disk.sh reads them over NFS.
set -u
O=/var/tmp/zc-run-logs/r177-local; mkdir -p $O
say() { echo "$(date +%T) $*"; }
[ "$(ss -Htn state established '( sport = :2049 )' | wc -l)" = 0 ] || { say "a client is connected"; exit 1; }
DRIVES=${DRIVES:-0 1 2 3 4 5 6 7}
DEPTHS=${DEPTHS:-16 24 32 48 64 96 128}
ds() { awk -v d=nvme$1n1 '$3 == d {print $4, $7, $14}' /proc/diskstats; }
for d in $DRIVES; do
	f=$(cd /hs/nvme$d/zcbudget && ls f-* | tr '\n' ':' | sed 's/:$//')
	[ -n "$f" ] || { say "no f-* files on /hs/nvme$d"; exit 1; }
	for q in $DEPTHS; do
		T=$O/nvme$d-q$q
		(
			sleep 3; a=$(ds $d); t0=$(date +%s%N)
			sleep 6; b=$(ds $d); t1=$(date +%s%N)
			echo "$a $b $t0 $t1" > $T.ds
		) & sp=$!
		fio --ioengine=io_uring --fixedbufs=1 --registerfiles=1 --direct=1 \
			--rw=randread --bs=4k --numjobs=4 --iodepth=$((q / 4)) \
			--norandommap=1 --randrepeat=0 --time_based --ramp_time=2 --runtime=8 \
			--group_reporting --output-format=json --output=$T.json \
			--name=nvme$d --directory=/hs/nvme$d/zcbudget --filename=$f > $T.out 2>&1
		wait $sp
		python3 -I - $T <<'PY'
import json, sys
t = sys.argv[1]
r = json.load(open(t + '.json'))['jobs'][0]['read']
r0, m0, w0, r1, m1, w1, t0, t1 = map(int, open(t + '.ds').read().split())
ms = (t1 - t0) / 1e6
n = r1 - r0
print(f"{t.split('/')[-1]}: fio {r['iops'] / 1e3:.0f} k IOPS, clat {r['clat_ns']['mean'] / 1e3:.0f} us mean, "
      f"{float(r['clat_ns']['percentile']['99.000000']) / 1e3:.0f} us p99 | drive {n / ms:.0f} k reads/s, "
      f"{1e3 * (m1 - m0) / max(n, 1):.0f} us a read, {(w1 - w0) / ms:.1f} in flight")
PY
	done
done
say "iops-local all done"
