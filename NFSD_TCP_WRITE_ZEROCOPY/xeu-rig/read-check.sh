#!/bin/bash
# read-check.sh <n>: the READ pass (Mike, 16 November), the twin of
# write-check.sh.  READs are locked at 81.0 GB/s with the client's rsize
# at 256 KiB (Mike, 16 November; 64 GB/s at rsize 1 MiB before): any
# change to a path READs take (the kernel's network, TCP, SUNRPC, nfsd,
# VFS, block or NVMe paths, xeu, or settled.sh) is checked with one
# two-port read run on all eight drives at the settled setting.  It
# passes at 81.0 GB/s or more with no new kernel warning; 80.0 to 80.99
# is run once more (RERUN); below 80.0, or below 81.0 twice, is a
# regression.  The mark is 81.0 since 30 November (Mike: "yes, raise
# the READ mark to 81"), after FLAMEGRAPH round 229's passes without
# the trim read 81.51 to 82.89 (t2-r2006 to r2009), and RERUN starts at
# 80.0 since the same evening (Mike: "keep 81 and widen the rerun band
# to 80.0"), after t2-r2012 read 79.98 with nothing changed (six of
# seven passes without the trim at 81 or more).  It was 77.6 from
# 18 November, late (Mike: "raise the READ mark to the same" as the
# WRITE mark), after FLAMEGRAPH round 136's READ passes read 79.27 to
# 82.24 (t2-r1113, r1116, r1121); it was 71.5 before that, and 73.0 (RERUN from 72.5) until Mike relaxed it on
# 16 November for the run-to-run spread ("relax it down to 71.5
# until we're able to eek out more wins and get performance to be more
# reliable"): build 534's own sunrpc read 69.82 to 73.47 at the
# settled setting that day.
#
# The shape is round 104's read runs (run645.sh) without the profile:
# WARM=10 RUNTIME=40 after a 120 s rest, but fio
# reads 1 MiB at a time (Mike, 16 November: 8 MiB was for the MD
# stripes, which are gone), the client's rsize 256 KiB, the drives'
# largest command (MDTS 6, max_hw_sectors_kb 256).  Build 534 read
# 63.50 at rsize 1 MiB (t2-r734), 67.59 at 512 KiB (r736) and 73.47 at
# 256 KiB (r737).  WARM, RUNTIME, REST, BS and RSIZE override, and JOBS:
# fio jobs a port (16, twoport.sh's default: 4 on each of the port's 4
# filesystems, at iodepth 16), which build 558's 84.32 ran at; a pass at
# another JOBS does not compare with it (FLAMEGRAPH round 268).
#
# The files are kept from one read check to the next (twoport.sh's
# KEEP_FILES, Mike, 17 November: reproducibility between read checks):
# the first fills them and marks every export, the next read them as
# they are.  The trim leaves them (fstrim discards only free blocks).
# KEEP_FILES=0 fills new files and deletes them after.
#
# No trim before the pass since 30 November (Mike: "yes, make TRIM=0
# the READ pass default"; FLAMEGRAPH round 229).  Each fstrim discards
# about 13.7 TiB of free space on every drive (XFS does not remember what
# it trimmed), and back-to-back passes with it fell from 83.38 to 79.67
# GB/s (t2-r2000 to r2005), while four without it read 81.51 to 82.89
# with no fall (t2-r2006 to r2009).  TRIM=1 trims as before.
#
# fio reads on io_uring with registered buffers (Mike, 17 November:
# "make io_uring with fixedbufs the READ pass's engine"; FLAMEGRAPH round
# 107): its buffers are pinned once, so the NFS client no longer pins and
# walks them for every READ, a quarter less of its submission and none
# of its pinning.  The READ pass read 80.39 GB/s on it (t2-r867) against
# 79.24 on libaio (t2-r859, after a write check, part from the server's
# page cache).  Passes before t2-r867 are libaio's.  IOENGINE and
# FIXEDBUFS override (IOENGINE=libaio for the old engine, FIXEDBUFS=0
# for io_uring without registered buffers); the fill stays on libaio,
# so the kept files hold either way.
export IOENGINE=${IOENGINE:-io_uring}
[ "$IOENGINE" = io_uring ] && export FIXEDBUFS=${FIXEDBUFS-1} || export FIXEDBUFS=
cd "$(dirname "$0")" || exit 1
. ./common.sh
n=${1:?read-check.sh <run number>}
say() { echo "$(date +%T) $*"; }
[ "$(cat /sys/kernel/kexec_crash_loaded)" = 1 ] || { say "kdump not armed"; exit 1; }
[ "$(df --output=avail -k / | tail -1)" -gt 1572864 ] || { say "root has under 1.5 GB free"; exit 1; }
O=$L/t2-r$n; mkdir -p $O
client_free || { say "client not free"; exit 1; }
./settled.sh apply > $O/apply.txt 2>&1 || { say "not settled: $(grep -E 'BAD|FAILED' $O/apply.txt | head -3)"; exit 1; }
ping -c1 -W2 192.168.1.106 > /dev/null && ping -c1 -W2 192.168.0.106 > /dev/null || { say "a port does not answer"; exit 1; }
# TRIM=1 trims the drives first, as the pass did until 30 November.
# TWO_TRIM is twoport.sh's trim of each drive as it exports it, right
# before the load, which every pass had until 2 December (FLAMEGRAPH round
# 250 found it).  0 by default since then (Mike: "we need to disable all
# trims"): round 256 found the trims, wherever they run, leave the drives
# slow for the passes after (the no-trim passes t2-r2130 to r2132 had
# followed a trimming WRITE pass by 13 minutes).
TRIM=${TRIM:-0} TWO_TRIM=${TWO_TRIM:-0}
sync; [ "$TRIM" = 0 ] || for d in 0 1 2 3 4 5 6 7; do fstrim /hs/nvme$d; done; sleep ${REST:-120}
dmesg > $O/dmesg.0
env FS_A="/hs/nvme0 /hs/nvme1 /hs/nvme2 /hs/nvme3" FS_B="/hs/nvme4 /hs/nvme5 /hs/nvme6 /hs/nvme7" \
	WARM=${WARM:-10} RUNTIME=${RUNTIME:-40} JOBS=${JOBS:-16} RW=read BS=${BS:-1M} RSIZE=${RSIZE:-262144} KEEP_FILES=${KEEP_FILES:-1} RWTSV=$O/rw.tsv TAG=read-check \
	TRIM=$TWO_TRIM WRITES=$TWO_WRITES BUDGET_PAGES=8198 ./twoport.sh $O/run ab > $O/run.log 2>&1 ||
	{ say "run failed: $(grep -E 'BAD|FAILED|no answer|not free' $O/run.log | head -3)"; exit 1; }
dmesg > $O/dmesg.1
hung=$(diff $O/dmesg.0 $O/dmesg.1 | grep -v 'tracing to debugfs is deprecated' | grep -c -i -E 'hung|blocked for more|soft lockup|rcu.*stall|WARNING|BUG|NETDEV WATCHDOG|timed out|timeout')
gbs=$(grep '^total' $O/run.log | grep -oE '[0-9]+\.[0-9]+' | head -1)
v=$(awk -v g="$gbs" -v h=$hung 'BEGIN {
	if (g == "" || h) print "FAIL"; else if (g >= 81.0) print "PASS";
	else if (g >= 80.0) print "RERUN"; else print "FAIL" }')
# A port whose placement saw fewer flows than it has connections
# (twoport.sh's "short:" line, FLAMEGRAPH round 256) is named here: such
# a port read about 1.5 GB/s slower before the placement was fixed.
short=$(grep -h 'short:' $O/run/geometry.txt 2>/dev/null | paste -sd';')
say "t2-r$n read check: $v | $(grep '^total' $O/run.log) | new kernel warnings $hung${short:+ | SHORT PLACEMENT: $short}"
grep -E '^  read:|^port |drives of' $O/run.log | sed 's/^/    /'
./settled.sh apply > $O/apply-after.txt 2>&1; say "after: $(tail -1 $O/apply-after.txt)"
[ $v = PASS ]
