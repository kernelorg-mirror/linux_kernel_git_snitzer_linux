#!/bin/bash
# alias230.sh: FLAMEGRAPH round 230 (Mike, 30 November: "try both a READ
# and IOPS pass with SRV_ALIAS=1").  SRV_ALIAS=1 mounts each drive from a
# server address of its own, so each mount has its own nconnect
# connections (64 a port at nconnect 16) instead of a port's four mounts
# sharing 16.  1: the READ pass with SRV_ALIAS=1 (otherwise
# read-check.sh as settled: no trim, mark 81.0).  2: an IOPS run at
# settled-iops.sh, whose setting already has SRV_ALIAS=1 (nconnect 12, 96
# connections), nfs4k.sh at iodepth 96 as round 225 ran it.
cd /home/serviceadmin/snitm/kernel/linux/NFSD_TCP_WRITE_ZEROCOPY/xeu-rig || exit 1
. ./common.sh > /dev/null 2>&1
G=$L/alias-230; mkdir -p $G
say() { echo "$(date +%T) $*"; }
n=$(ls -d $L/t2-r[0-9]* 2>/dev/null | sed 's/.*t2-r//' | grep -E '^[0-9]+$' | sort -n | tail -1); N0=$((n + 1))
for i in $N0 $((N0 + 1)); do [ -e $L/t2-r$i ] && { say "t2-r$i exists"; exit 1; }; done
n=$N0
SRV_ALIAS=1 ./read-check.sh $n > $G/t2-r$n.log 2>&1
say "READ pass, SRV_ALIAS=1, t2-r$n: $(grep 'read check' $G/t2-r$n.log | tail -1 | sed 's/.*read check: //') | connections $(grep -c '^ESTAB' $L/t2-r$n/run/ss-client.txt) | drives $(grep -h 'drives of' $L/t2-r$n/run/drives.txt | sed 's/drives of \(.\) .*reading \([0-9.]* to [0-9.]*\).*/\1 \2/' | paste -sd',')"
n=$((n + 1))
./step.sh $G iops-$n ./settled-iops.sh run ../FLAMEGRAPH/108-4k-randread/nfs4k.sh $n:96 > $G/t2-r$n.log 2>&1
say "IOPS, settled-iops.sh (SRV_ALIAS=1, nconnect 12), t2-r$n: $(grep -E "t2-r$n 4k" $G/t2-r$n.log | tail -1)"
./settled.sh audit rest 2>&1 | tail -1
say "alias230 all done"
