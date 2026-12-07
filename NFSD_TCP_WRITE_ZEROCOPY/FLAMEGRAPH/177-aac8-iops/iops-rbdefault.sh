#!/bin/bash
# iops-rbdefault.sh: FLAMEGRAPH round 177, IOPS at the new settled
# defaults (the rtc rebalancer every 250 ms with svc_rtc_rebalance_count
# Y in settled.sh, e9c355385f49e; coalescing at 3 in settled-iops.sh),
# plain and profiled (Mike, 22 November: "run 3 IOPS runs at the new
# settled defaults, and one profile run to see why we might be averaging
# lower than the 3.8M we've seen is possible").  t2-r1465 ran first on
# its own; here t2-r1466 and r1467 through 174's iops.sh, then t2-r1468
# through round 175's profile-place.sh (RTC_SNAP=1, SUNRPC_SV the
# running F1BC), each with each drive's diskstats and interrupts a
# second and rtc_stats at the load's fourth and sixteenth seconds (the
# connections a CPU and the moves made).
set -u
X=/home/serviceadmin/snitm/kernel/linux/NFSD_TCP_WRITE_ZEROCOPY/xeu-rig; cd "$X" || exit 1
. ./common.sh > /dev/null 2>&1
SV=F1BC30107C68CFF14BCCBAF NSV=FDC929E3275B75DD934AAAC
RS=/sys/kernel/debug/nfsd/rtc_stats
say() { echo "$(date +%T) $*"; }
for n in 1466 1467 1468; do [ -e $L/t2-r$n ] && { say "t2-r$n exists"; exit 1; }; done
[ "$(ss -Htn state established '( sport = :2049 )' | wc -l)" = 0 ] || { say "a client is connected"; exit 1; }
[ "$(cat /sys/module/sunrpc/srcversion)" = $SV ] && [ "$(cat /sys/module/nfsd/srcversion)" = $NSV ] ||
	{ say "running sunrpc $(cat /sys/module/sunrpc/srcversion), nfsd $(cat /sys/module/nfsd/srcversion)"; exit 1; }
say "sunrpc $SV, nfsd $NSV; $(./settled.sh audit rest 2>&1 | tail -1)"
waitsec() { local W=$1 s=$2; until [ -f $W ] && [ $(wc -l < $W) -ge $s ]; do sleep 0.2; done; }
samples() {	# samples <n>: diskstats, interrupts, rtc_stats (s16 left to profile-place.sh when it takes it)
	local O=$L/t2-r$1 W=$L/t2-r$1/run/wire-sec.tsv i
	waitsec $W 2; mkdir -p $O/conn
	for i in $(seq 24); do
		[ $i = 3 ] && [ ! -f $O/conn/rtc-s4.txt ] && cat $RS > $O/conn/rtc-s4.txt
		[ $i = 15 ] && [ ! -f $O/conn/rtc-s16.txt ] && cat $RS > $O/conn/rtc-s16.txt
		echo "t $(date +%s.%N)"; awk '$3 ~ /^nvme[0-7]n1$/' /proc/diskstats
		echo "t $(date +%s.%N)" >&3; grep -E ' nvme[0-7]q[0-9]+$' /proc/interrupts >&3; cat /proc/softirqs >&3
		sleep 1
	done > $O/conn/diskstats.txt 3> $O/conn/irq.txt
}
hist() { awk '$1=="conn"{n[$4]++} $1=="rebalanced"{r=$2} END{for(c in n) h[n[c]]++; for(k=1;k<=5;k++) printf "%d ", h[k]+0; printf "| rebalanced %s", r}' $1; }
for n in 1466 1467; do
	samples $n & sp=$!
	../FLAMEGRAPH/174-kernel-ee747d2/iops.sh $n
	wait $sp
	for t in s4 s16; do echo "  $t: CPUs holding 1..5: $(hist $L/t2-r$n/conn/rtc-$t.txt)"; done
done
samples 1468 & sp=$!
RTC_SNAP=1 SUNRPC_SV=$SV ../FLAMEGRAPH/175-xfs-ilock/profile-place.sh 1468 1
wait $sp
for t in s4 s16; do echo "  t2-r1468 $t: CPUs holding 1..5: $(hist $L/t2-r1468/conn/rtc-$t.txt)"; done
say "after: $(./settled.sh audit rest 2>&1 | tail -1)"
say "iops-rbdefault all done"
