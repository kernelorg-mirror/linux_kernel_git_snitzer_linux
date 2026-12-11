#!/bin/bash
# count-sends.sh <n>: FLAMEGRAPH round 172, the server's TCP send of a
# 4 KiB READ's reply (Mike, 20 November: "go with option 3, the server's
# TCP send").  One settled-iops.sh run of nfs4k.sh <n>:96 and, from the
# load's eighth second, 8 s of sends.bt (bpftrace) on the server, the
# READs counted over the same 8 s: sends, transmits and splits a READ.
cd /home/serviceadmin/snitm/kernel/linux/NFSD_TCP_WRITE_ZEROCOPY/xeu-rig || exit 1
. ./common.sh
n=${1:?count-sends.sh <n>}; O=$L/t2-r$n; P=../FLAMEGRAPH/172-tcp-send
[ -e $O ] && { echo "t2-r$n exists"; exit 1; }
mkdir -p $O
reads() { awk '/^proc3 /{print $9}' /proc/net/rpc/nfsd; }
(
	W=$O/run/wire-sec.tsv
	for i in $(seq 1500); do [ -f $W ] && [ $(wc -l < $W) -ge 8 ] && break; sleep 0.2; done
	r0=$(reads); bpftrace $P/sends.bt > $O/sends.txt 2>&1; r1=$(reads)
	echo "reads $((r1 - r0))" > $O/sends-window.txt
) &
./settled-iops.sh run ../FLAMEGRAPH/108-4k-randread/nfs4k.sh $n:96; rc=$?
wait
cat $O/sends-window.txt $O/sends.txt
exit $rc
