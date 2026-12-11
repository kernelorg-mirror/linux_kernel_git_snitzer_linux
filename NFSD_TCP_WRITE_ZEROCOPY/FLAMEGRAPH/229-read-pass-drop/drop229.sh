#!/bin/bash
# drop229.sh: FLAMEGRAPH round 229, step 1 (Mike, 30 November: "go
# ahead").  The READ pass fell from about 82 to about 80 GB/s between
# t2-r1883 and t2-r1910, on one server boot whose uptime grew from about
# 6 to 26 hours.  Does a state the server builds over its boot slow it?
# One control pass as the server is, then drop the server's caches
# (drop_caches 3) and compact its memory (compact_memory), then two
# passes.  Before each pass, the server's memory state (meminfo,
# buddyinfo, the largest slabs) into $G.
cd /home/serviceadmin/snitm/kernel/linux/NFSD_TCP_WRITE_ZEROCOPY/xeu-rig || exit 1
. ./common.sh > /dev/null 2>&1
G=$L/drop-229; mkdir -p $G
say() { echo "$(date +%T) $*"; }
n=$(ls -d $L/t2-r[0-9]* 2>/dev/null | sed 's/.*t2-r//' | grep -E '^[0-9]+$' | sort -n | tail -1); N0=$((n + 1))
for i in $(seq $N0 $((N0 + 2))); do [ -e $L/t2-r$i ] && { say "t2-r$i exists"; exit 1; }; done
mem() {
	cat /proc/meminfo > $G/meminfo-$1.txt
	cat /proc/buddyinfo > $G/buddyinfo-$1.txt
	sort -k3 -n -r /proc/slabinfo 2>/dev/null | head -25 > $G/slab-$1.txt
	grep -E '^(compact|pgmigrate|thp)' /proc/vmstat > $G/vmstat-$1.txt
	say "$1: free $(awk '/MemFree/{printf "%.1f", $2/1048576}' /proc/meminfo) GiB, cached $(awk '/^Cached/{printf "%.1f", $2/1048576}' /proc/meminfo) GiB, order>=9 blocks $(awk '/Normal/{s=0; for (i=14; i<=NF; i++) s+=$i; print s}' /proc/buddyinfo | paste -sd+)"
}
pass() {
	./settled.sh audit rest > $G/audit-$2.txt 2>&1
	say "$1: $(tail -1 $G/audit-$2.txt)"
	mem $2
	./read-check.sh $2 > $G/t2-r$2.log 2>&1
	say "$1: READ pass t2-r$2: $(grep 'read check' $G/t2-r$2.log | tail -1)"
}
say "uptime $(uptime -p)"
n=$N0
pass control $n; n=$((n + 1))
mem before-drop
sync; echo 3 > /proc/sys/vm/drop_caches; echo 1 > /proc/sys/vm/compact_memory
mem after-drop
pass dropped-1 $n; n=$((n + 1))
pass dropped-2 $n
say "drop229 all done"
