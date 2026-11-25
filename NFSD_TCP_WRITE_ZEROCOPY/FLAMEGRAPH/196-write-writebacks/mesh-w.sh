#!/bin/bash
# [SV=<sunrpc srcversion>] mesh-w.sh <n>: FLAMEGRAPH round 196, step 1
# (Mike, 25 November: "start round 196 on WRITE's write-backs to DRAM").
# One write-check.sh pass on the stack loaded (EF5C unless SV names
# another) at WARM=5 RUNTIME=20, and from the run's sixth second 8 s of
# the mesh's counters, round 192's set (memory requests, the system
# cache's misses, fills, evictions and accesses, the PCIe nodes' read
# and write data beats: here the drives' reads and the NIC's writes)
# into mesh.txt, with the WRITEs over the same 8 s.  The rates, at 64
# bytes an event, go to mesh-rates.txt.
set -u
X=/home/serviceadmin/snitm/kernel/linux/NFSD_TCP_WRITE_ZEROCOPY/xeu-rig; cd "$X" || exit 1
. ./common.sh > /dev/null 2>&1
n=${1:?mesh-w.sh <n>}; O=$L/t2-r$n
say() { echo "$(date +%T) $*"; }
[ -e $O ] && { say "t2-r$n exists"; exit 1; }
SV=${SV:-EF5C4F276ACB7ADF5A4CCA3}
[ "$(cat /sys/module/sunrpc/srcversion)" = $SV ] || { say "sunrpc is not $SV"; exit 1; }
mkdir -p $O
writes() { awk '/^proc3 /{print $10}' /proc/net/rpc/nfsd; }
E=arm_cmn/hnf_mc_reqs/,arm_cmn/hnf_cache_miss/,arm_cmn/hnf_cache_fill/,arm_cmn/hnf_slc_eviction/,arm_cmn/hnf_slc_sf_cache_access/
for s in 0 1 2; do E=$E,arm_cmn/rnid_s${s}_rdata_beats/,arm_cmn/rnid_s${s}_wdata_beats/; done
(
	W=$O/run/wire-sec.tsv
	for i in $(seq 1500); do [ -f $W ] && [ $(wc -l < $W) -ge 6 ] && break; sleep 0.2; done
	w0=$(writes)
	perf stat -a -x, -e $E -o $O/mesh.txt -- sleep 8
	echo "writes $(( $(writes) - w0 )) in 8 s" > $O/mesh-window.txt
) &
WARM=5 RUNTIME=20 ./write-check.sh $n; rc=$?
wait
awk -F, '$3 ~ /arm_cmn/ {e=$3; gsub(/arm_cmn\/|\//, "", e); printf "%-26s %8.1f GB/s at 64 B (live %s%%)\n", e, $1*64/8e9, $5}' $O/mesh.txt | tee $O/mesh-rates.txt
cat $O/mesh-window.txt
say "mesh-w done"
exit $rc
