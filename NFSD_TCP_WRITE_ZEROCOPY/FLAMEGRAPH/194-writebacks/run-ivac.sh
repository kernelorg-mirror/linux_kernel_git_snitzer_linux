#!/bin/bash
# run-ivac.sh: FLAMEGRAPH round 194, ivac-test/ivac_test.ko four times at
# rest (mode 0, 1, 0, 1), each insmod one step.sh step pinned to CPU 30,
# with the mesh's memory, system cache and eviction counters around it.
# The module fails its own load (-EAGAIN) after printing one line.
set -u
X=/home/serviceadmin/snitm/kernel/linux/NFSD_TCP_WRITE_ZEROCOPY/xeu-rig; cd "$X" || exit 1
. ./common.sh > /dev/null 2>&1
K=/var/tmp/zc-run-logs/ivac-test-194/ivac_test.ko O=/var/tmp/zc-run-logs/ivac-194
mkdir -p $O
[ "$(ss -Htn state established '( sport = :2049 )' | wc -l)" = 0 ] || { echo "a client is connected"; exit 1; }
E=arm_cmn/hnf_mc_reqs/,arm_cmn/hnf_slc_eviction/,arm_cmn/hnf_cache_fill/,arm_cmn/hnf_cache_miss/
for r in 1:0 2:1 3:0 4:1; do
	k=${r%:*} m=${r#*:}
	./step.sh $O ivac-$k-mode$m perf stat -a -x, -e $E -o $O/mesh-$k.txt -- taskset -c 30 insmod $K mode=$m secs=3
	line=$(dmesg | grep 'ivac_test:' | tail -1 | sed 's/^\[[^]]*\] //')
	awk -F, -v l="$line" -v k=$k '$3 ~ /arm_cmn/ {e=$3; gsub(/arm_cmn\/|\//, "", e); v[e]=$1} /seconds time elapsed/ {} END {printf "run %s: %s\n  memory %.1f GB/s, evictions %.1f, fills %.1f, misses %.1f (over the whole insmod)\n", k, l, v["hnf_mc_reqs"]*64/3.3e9, v["hnf_slc_eviction"]*64/3.3e9, v["hnf_cache_fill"]*64/3.3e9, v["hnf_cache_miss"]*64/3.3e9}' $O/mesh-$k.txt | tee -a $O/summary.txt
	sleep 2
done
