#!/bin/bash
# base-210.sh: FLAMEGRAPH round 210, where things stand after round 208
# (Mike, 28 November: "please run a WRITE, READ and IOPS pass (2 each)
# with the settled settings.  then collect a profile run for IOPS so we
# can pick the next round").  tardis2 on build 553's own modules, the
# client on its updates/ stack (0474c66d0e5fc + ac8e88107b21d, nfs
# 3CA0F76EBA5CA58A299C280), the settled setting:
#   t2-r1864, r1865  WRITE pass (write-check.sh)
#   t2-r1866, r1867  READ pass with the frame (186's frame.sh)
#   t2-r1868, r1869  IOPS (settled-iops.sh run nfs4k.sh <n>:96)
#   t2-r1870         IOPS with the server profiled (160's profile.sh)
#   t2-r1871         IOPS with the client profiled (161's profile-client.sh)
cd /home/serviceadmin/snitm/kernel/linux/NFSD_TCP_WRITE_ZEROCOPY/xeu-rig || exit 1
. ./common.sh > /dev/null 2>&1
G=/var/tmp/zc-run-logs/base-210; mkdir -p $G
say() { echo "$(date +%T) $*"; }
for n in $(seq 1864 1871); do [ -e $L/t2-r$n ] && { say "t2-r$n exists"; exit 1; }; done
say "server sunrpc $(cat /sys/module/sunrpc/srcversion) nfsd $(cat /sys/module/nfsd/srcversion) xeu $(cat /sys/module/xeu/srcversion); client nfs $($SSHC cat /sys/module/nfs/srcversion) sunrpc $($SSHC cat /sys/module/sunrpc/srcversion)"
./settled.sh audit rest 2>&1 | tail -1
cpu() { echo "$1" | awk -v n=$2 '{ for (i = 1; i <= NF; i++) { if ($i == "IOPS") m = $(i - 2); if ($i == "busy") { k++; if (k == 1) s = $(i + 1); if (k == 2) c = $(i + 1) } } sub("%", "", s); sub("%", "", c); printf "t2-r%s: server %.2f us, client %.2f us of CPU a READ\n", n, s / 100 * 64 / m, c / 100 * 48 / m }'; }
for n in 1864 1865; do
	./step.sh $G write-$n ./write-check.sh $n > $G/t2-r$n.log 2>&1
	say "WRITE $(grep 'write check' $G/t2-r$n.log | tail -1)"
done
for n in 1866 1867; do
	./step.sh $G read-$n ../FLAMEGRAPH/186-read-pass-profile/frame.sh $n > $G/t2-r$n.log 2>&1
	say "READ $(grep 'read check' $G/t2-r$n.log | tail -1)"
	cat $L/t2-r$n/frame.txt 2>/dev/null
done
for n in 1868 1869; do
	./step.sh $G iops-$n ./settled-iops.sh run ../FLAMEGRAPH/108-4k-randread/nfs4k.sh $n:96 > $G/t2-r$n.log 2>&1
	line=$(grep -E "t2-r$n " $G/t2-r$n.log | tail -1); say "IOPS $(echo "$line" | cut -d' ' -f2-)"; cpu "$line" $n
done
./step.sh $G prof-srv-1870 ../FLAMEGRAPH/160-read-cost/profile.sh 1870 > $G/t2-r1870.log 2>&1
line=$(grep -E "t2-r1870 " $G/t2-r1870.log | tail -1); say "IOPS, server profiled: $(echo "$line" | cut -d' ' -f2-)"; cpu "$line" 1870
./step.sh $G prof-cli-1871 ../FLAMEGRAPH/161-client-cost/profile-client.sh 1871 > $G/t2-r1871.log 2>&1
line=$(grep -E "t2-r1871 " $G/t2-r1871.log | tail -1); say "IOPS, client profiled: $(echo "$line" | cut -d' ' -f2-)"; cpu "$line" 1871
./settled.sh audit rest 2>&1 | tail -1
say "base-210 all done"
