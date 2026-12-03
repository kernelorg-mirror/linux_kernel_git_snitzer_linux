#!/bin/bash
# iops.sh: FLAMEGRAPH round 174, the IOPS run on build 546 (Mike, 21
# November: "just do a single IOPS run at 96 as part of the current
# round at the end, after WRITE and READ passes").  One
# 4 KiB random-READ run at settled-iops.sh (nfs4k.sh, iodepth 96,
# nconnect 12), t2-r1330, as round 173's ab-loops.sh ran each
# but with no A/B switch: build 546 has none.  It prints IOPS, the
# CPU a READ on each end and the rtc send counters.  iops.sh [n]: the
# run number, 1330 when not given.
cd /home/serviceadmin/snitm/kernel/linux/NFSD_TCP_WRITE_ZEROCOPY/xeu-rig || exit 1
. ./common.sh > /dev/null 2>&1
N=${1:-1330}
RS=/sys/kernel/debug/nfsd/rtc_stats
say() { echo "$(date +%T) $*"; }
for n in $(seq $N $N); do [ -e $L/t2-r$n ] && { say "t2-r$n exists"; exit 1; }; done
[ "$(cat /sys/kernel/kexec_crash_loaded)" = 1 ] || { say "kdump not armed"; exit 1; }
[ "$(ss -Htn state established '( sport = :2049 )' | wc -l)" = 0 ] || { say "NFS connections are up"; exit 1; }
say "running: $(uname -r), sunrpc $(cat /sys/module/sunrpc/srcversion), nfsd $(cat /sys/module/nfsd/srcversion)"
for n in $(seq $N $N); do
	say "t2-r$n"
	cat $RS > /dev/shm/zc-rs.0 2>/dev/null
	line=$(./settled-iops.sh run ../FLAMEGRAPH/108-4k-randread/nfs4k.sh $n:96 2>&1 | grep -E "t2-r$n 4k" | tail -1)
	cat $RS > /dev/shm/zc-rs.1 2>/dev/null
	mkdir -p $L/t2-r$n/conn
	join /dev/shm/zc-rs.0 /dev/shm/zc-rs.1 | awk '{print $1, $3 - $2}' > $L/t2-r$n/conn/rtc_stats.delta
	echo "$line" | cut -d' ' -f2- | sed 's/ | files[^|]*//'
	echo "$line" | awk -v n=$n '{ for (i = 1; i <= NF; i++) { if ($i == "IOPS") m = $(i - 2); if ($i == "busy") { k++; if (k == 1) s = $(i + 1); if (k == 2) c = $(i + 1) } } sub("%", "", s); sub("%", "", c); if (m) printf "t2-r%s: server %.2f us, client %.2f us of CPU a READ\n", n, s / 100 * 64 / m, c / 100 * 48 / m }'
	awk '{v[$1]=$2} END{if (v["send_batches"]) printf "  replies/pass %.2f budget_exhausted %d send_nospace %d\n", v["sends"]/v["send_batches"], v["budget_exhausted"], v["send_nospace"]}' $L/t2-r$n/conn/rtc_stats.delta
done
# The audit is of the host at rest, so no EXP_ override a caller passed
# in (EXP_NVME_COAL for a run, say) is to reach it.
say "after: $(env $(env | sed -n 's/^\(EXP_[A-Za-z0-9_]*\)=.*/-u \1/p') ./settled.sh audit rest 2>&1 | tail -1)"
say "iops done"
