#!/bin/bash
# ab-ili.sh: FLAMEGRAPH round 175's A/B of "xfs: do not take the inode
# log item's lock to map a read" (Mike, 21 November: "write the
# ili_lock change and A/B it"; "add an explicit _ab modparam that can be
# changed at runtime").  On the one-shot entry ofp-rocky-546-xfs175.conf,
# whose initramfs carries the round's xfs.ko (srcversion
# 9A7D8BF14466BCC1EC7D5E9): root is on XFS, so the module is the boot's.
# sunrpc.ko from updates/ with 90dc57ab3a9b7 (srcversion
# 37B9A8B49BA729DC4DCCB16, Mike: "yes, put it in updates/"), the same on
# both arms.
# Y skips ili_lock on a read, N takes it as before.  Y N Y N Y N Y N,
# t2-r1335 to r1342, one IOPS run each at settled-iops.sh (nfs4k.sh,
# iodepth 96); profile-net.sh at Y (t2-r1343); the WRITE and READ passes
# at Y (t2-r1344, r1345).  The switch is left at Y.
cd /home/serviceadmin/snitm/kernel/linux/NFSD_TCP_WRITE_ZEROCOPY/xeu-rig || exit 1
. ./common.sh > /dev/null 2>&1
G=/var/tmp/zc-run-logs/546; mkdir -p $G
PRM=/sys/module/xfs/parameters/read_skip_ili_ab
RS=/sys/kernel/debug/nfsd/rtc_stats
say() { echo "$(date +%T) $*"; }
for n in $(seq 1335 1345); do [ -e $L/t2-r$n ] && { say "t2-r$n exists"; exit 1; }; done
[ "$(cat /sys/kernel/kexec_crash_loaded)" = 1 ] || { say "kdump not armed"; exit 1; }
[ "$(cat /sys/module/xfs/srcversion)" = 9A7D8BF14466BCC1EC7D5E9 ] && [ -e $PRM ] ||
	{ say "not round 175's xfs.ko: xfs $(cat /sys/module/xfs/srcversion)"; exit 1; }
[ "$(cat /sys/module/sunrpc/srcversion)" = 37B9A8B49BA729DC4DCCB16 ] ||
	{ say "not round 175's sunrpc.ko from updates/: sunrpc $(cat /sys/module/sunrpc/srcversion)"; exit 1; }
[ "$(ss -Htn state established '( sport = :2049 )' | wc -l)" = 0 ] || { say "NFS connections are up"; exit 1; }
say "running: $(uname -r), xfs $(cat /sys/module/xfs/srcversion), sunrpc $(cat /sys/module/sunrpc/srcversion), nfsd $(cat /sys/module/nfsd/srcversion)"
say "$(./settled.sh apply 2>&1 | tail -1)"
for x in 1335:Y 1336:N 1337:Y 1338:N 1339:Y 1340:N 1341:Y 1342:N; do
	n=${x%:*}; echo ${x#*:} > $PRM
	say "t2-r$n arm read_skip_ili_ab $(cat $PRM)"
	cat $RS > /dev/shm/zc-rs.0
	line=$(./settled-iops.sh run ../FLAMEGRAPH/108-4k-randread/nfs4k.sh $n:96 2>&1 | grep -E "t2-r$n 4k" | tail -1)
	cat $RS > /dev/shm/zc-rs.1
	mkdir -p $L/t2-r$n/conn
	join /dev/shm/zc-rs.0 /dev/shm/zc-rs.1 | awk '{print $1, $3 - $2}' > $L/t2-r$n/conn/rtc_stats.delta
	echo "$line" | cut -d' ' -f2- | sed 's/ | files[^|]*//'
	echo "$line" | awk -v n=$n '{ for (i = 1; i <= NF; i++) { if ($i == "IOPS") m = $(i - 2); if ($i == "busy") { k++; if (k == 1) s = $(i + 1); if (k == 2) c = $(i + 1) } } sub("%", "", s); sub("%", "", c); if (m) printf "t2-r%s: server %.2f us, client %.2f us of CPU a READ\n", n, s / 100 * 64 / m, c / 100 * 48 / m }'
	awk '{v[$1]=$2} END{if (v["send_batches"]) printf "  replies/pass %.2f budget_exhausted %d send_nospace %d\n", v["sends"]/v["send_batches"], v["budget_exhausted"], v["send_nospace"]}' $L/t2-r$n/conn/rtc_stats.delta
done
echo Y > $PRM
say "t2-r1343 profile at read_skip_ili_ab $(cat $PRM)"
../FLAMEGRAPH/165-server-net/profile-net.sh 1343 > $G/t2-r1343.prof.log 2>&1
grep -E "t2-r1343 4k" $G/t2-r1343.prof.log | tail -1 | cut -d' ' -f2- | sed 's/ | files[^|]*//'
grep -E '^READs|^XFS' $L/t2-r1343/stages.txt
perf script -i /dev/shm/zc-s160-1343.data -F ip,sym 2>/dev/null | awk -v R=$(awk '{print $2}' $L/t2-r1343/prof-window.txt) 'BEGIN{RS=""} {n=split($0,l,"\n"); split(l[1],a," "); split(l[2],b," "); if (a[2] ~ /^_raw_spin_(un)?lock$/ && (b[2]=="xfs_read_iomap_begin" || b[2]=="xfs_bmbt_to_iomap")) s++} END{printf "  ili_lock samples: %.4f us a READ (round 174 at N: 0.102)\n", s/999/R*1e6}'
say "the WRITE pass t2-r1344 at read_skip_ili_ab $(cat $PRM): $(./write-check.sh 1344 2>&1 | grep 'write check' | tail -1)"
say "the READ pass t2-r1345 at read_skip_ili_ab $(cat $PRM): $(./read-check.sh 1345 2>&1 | grep 'read check' | tail -1)"
say "after: read_skip_ili_ab $(cat $PRM); $(./settled.sh audit rest 2>&1 | tail -1)"
say "ab-ili all done"
