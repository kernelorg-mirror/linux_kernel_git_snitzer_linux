#!/bin/bash
# nic-dram.sh <n>: FLAMEGRAPH round 192, where the NIC's DRAM reads come
# from (Mike, 24 November: "start round 192 finding where the NIC's DRAM
# reads come from").  One READ pass at the settled setting on EF5C,
# round 186's frame.sh (its samples from the load's 20th second); from
# the 27th second 8 s of the mesh's counters (memory requests, the
# system cache's misses, fills, evictions and accesses, and the PCIe
# nodes' read and write data beats: the NIC's reads and the drives'
# writes as they enter the mesh) into mesh.txt; from the 36th second
# 8 s of age.bt, a reply's age from the drive's completion to its
# xmit and its transmit completion, into age.txt.
set -u
D=$(cd "$(dirname "$0")" && pwd)
X=/home/serviceadmin/snitm/kernel/linux/NFSD_TCP_WRITE_ZEROCOPY/xeu-rig; cd "$X" || exit 1
. ./common.sh > /dev/null 2>&1
n=${1:?nic-dram.sh <n>}; O=$L/t2-r$n
say() { echo "$(date +%T) $*"; }
[ -e $O ] && { say "t2-r$n exists"; exit 1; }
[ "$(cat /sys/module/sunrpc/srcversion)" = EF5C4F276ACB7ADF5A4CCA3 ] || { say "sunrpc is not EF5C"; exit 1; }
E=arm_cmn/hnf_mc_reqs/,arm_cmn/hnf_cache_miss/,arm_cmn/hnf_cache_fill/,arm_cmn/hnf_slc_eviction/,arm_cmn/hnf_slc_sf_cache_access/
for s in 0 1 2; do E=$E,arm_cmn/rnid_s${s}_rdata_beats/,arm_cmn/rnid_s${s}_wdata_beats/; done
../FLAMEGRAPH/186-read-pass-profile/frame.sh $n &
pid=$!
W=$O/run/wire-sec.tsv
at() { until { [ -f $W ] && [ $(wc -l < $W) -ge $1 ]; } || ! kill -0 $pid 2>/dev/null; do sleep 0.2; done; kill -0 $pid 2>/dev/null; }
if at 27; then
	say "t2-r$n: mesh counters 8 s"
	perf stat -a -x, -e $E -o $O/mesh.txt -- sleep 8
fi
if at 36; then
	say "t2-r$n: age trace 8 s"
	bpftrace -e "$(cat $D/age.bt) interval:s:8 { exit(); }" > $O/age.txt 2>&1
	say "t2-r$n: traced, $(grep 'mean age' $O/age.txt)"
fi
wait $pid
awk -F, '$3 ~ /arm_cmn/ {e=$3; gsub(/arm_cmn\/|\//, "", e); printf "%-26s %8.1f GB/s at 64 B, %8.1f at 32 B (live %s%%)\n", e, $1*64/8e9, $1*32/8e9, $5}' $O/mesh.txt | tee $O/mesh-rates.txt
say "nic-dram done"
