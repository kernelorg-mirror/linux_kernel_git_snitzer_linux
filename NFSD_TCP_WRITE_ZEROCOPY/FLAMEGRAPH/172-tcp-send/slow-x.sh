#!/bin/bash
# slow-x.sh: FLAMEGRAPH round 172, chasing X's slow runs (Mike, 20
# November: "yes, keep X and chase the slow X runs").  Six runs at X
# (sunrpc.svc_rtc_send_batch_ab Y), t2-r1301 to r1306, each one nfs4k.sh
# at iodepth 96 under settled-iops.sh, with the deltas over the whole
# run of nfsd's rtc_stats, nstat and the two ports' /proc/net/dev lines
# saved in $L/t2-r<n>/slowx/: counters only, nothing traced.
cd /home/serviceadmin/snitm/kernel/linux/NFSD_TCP_WRITE_ZEROCOPY/xeu-rig || exit 1
. ./common.sh > /dev/null 2>&1
PRM=/sys/module/sunrpc/parameters/svc_rtc_send_batch_ab
RS=/sys/kernel/debug/nfsd/rtc_stats
say() { echo "$(date +%T) $*"; }
for n in $(seq 1301 1306); do [ -e $L/t2-r$n ] && { say "t2-r$n exists"; exit 1; }; done
[ "$(cat /sys/module/sunrpc/srcversion)" = A7A7FCD04C94BE4314C888B ] && [ -e $PRM ] || { say "not on the A/B stack"; exit 1; }
echo Y > $PRM
T=$(mktemp -d)
for n in $(seq 1301 1306); do
	cat $RS > $T/rs.0; nstat -n; grep -E 'enp16[14]s0f0' /proc/net/dev > $T/dev.0
	line=$(./settled-iops.sh run ../FLAMEGRAPH/108-4k-randread/nfs4k.sh $n:96 2>&1 | grep -E "t2-r$n 4k" | tail -1)
	cat $RS > $T/rs.1; nstat > $T/nstat.txt; grep -E 'enp16[14]s0f0' /proc/net/dev > $T/dev.1
	O=$L/t2-r$n/slowx; mkdir -p $O
	join $T/rs.0 $T/rs.1 | awk '{print $1, $3 - $2}' > $O/rtc_stats.delta
	mv $T/nstat.txt $O/; paste $T/dev.0 $T/dev.1 > $O/dev.txt
	echo "$line" | cut -d' ' -f2- | sed 's/ | files[^|]*//'
	echo "$line" | awk -v n=$n '{ for (i = 1; i <= NF; i++) { if ($i == "IOPS") m = $(i - 2); if ($i == "busy") { k++; if (k == 1) s = $(i + 1); if (k == 2) c = $(i + 1) } } sub("%", "", s); sub("%", "", c); printf "t2-r%s: server %.2f us, client %.2f us of CPU a READ\n", n, s / 100 * 64 / m, c / 100 * 48 / m }'
	awk '{v[$1]=$2} END{printf "  replies/pass %.2f budget_exhausted %d send_full %d send_nospace %d fallback_partial %d send_more %d\n", v["sends"]/v["send_batches"], v["budget_exhausted"], v["send_full"], v["send_nospace"], v["fallback_partial"], v["send_more"]}' $O/rtc_stats.delta
done
rm -rf $T
say "after: $(./settled.sh audit rest 2>&1 | tail -1)"
say "slow-x all done"
