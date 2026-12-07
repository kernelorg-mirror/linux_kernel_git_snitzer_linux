#!/bin/bash
# client264.sh <first run>: FLAMEGRAPH rounds 264 and 265 on 106, once it
# was back (Mike, 3 December: "the 106 client is available again, we can
# test the nfs client changes completely with READ and WRITE and IOPS
# passes").  Two client stacks, both built with cbuild136.sh from 559's
# source:
#   B  H259, the client's updates/ (nfs 1CE3)
#   N  /root/zc-ckern/H265: H259's tree with 588beb43ebe51 (an O_DIRECT
#      READ released where its reply is handled, round 264) and
#      016ddafa7e7eb (a flexfiles DS READ the same, round 265): nfs 9836,
#      sunrpc 4CA9 as H259's
# 1. <n>: the trips counted on N (trips264.sh, probed): nfsiod's release
#    must be 0 a READ, against step 1's 0.94 on H259 (t2-r2205).
# 2. <n+1> to <n+8>: IOPS, B N N B N B B N, unprobed (settled-iops.sh,
#    nfs4k.sh at iodepth 96, as round 264's A/Bs).
# 3. With the client on N: the WRITE pass (write-check.sh, 77.6) and the
#    READ pass (read-check.sh, 81.0), each run once more on RERUN.
# The client is left on B (its updates/), whatever happens: installing N
# there is Mike's to say.
set -u
X=/home/serviceadmin/snitm/kernel/linux/NFSD_TCP_WRITE_ZEROCOPY/xeu-rig; cd "$X" || exit 1
. ./common.sh > /dev/null 2>&1
R=$X/../FLAMEGRAPH/264-client-trips G=$L/client-264; mkdir -p $G
say() { echo "$(date +%T) $*"; }
NFSM='sunrpc nfsv3 nfsv4 nfs_layout_flexfiles rpcsec_gss_krb5 rpcrdma'
BV=1CE3BFC4266B80C46CF1190 NV=9836D769B05FA5F3ED6705B NROOT=/root/zc-ckern/H265/root/
n=${1:?client264.sh <first run number>}
for i in $(seq $n $((n + 12))); do [ -e $L/t2-r$i ] && { say "t2-r$i exists"; exit 1; }; done
csrc() { $SSHC cat /sys/module/nfs/srcversion 2>/dev/null; }
arm() {	# arm B|N
	local w=$BV; [ $1 = N ] && w=$NV
	if [ "$(csrc)" != $w ]; then
		if [ $1 = N ]; then $SSHC "NFSM='$NFSM' /root/zc-csunrpc/cswap131.sh $NROOT 2>&1 | tail -1" > $G/swap.txt
		else $SSHC "NFSM='$NFSM' /root/zc-csunrpc/cswap131.sh stock 2>&1 | tail -1" > $G/swap.txt; fi
	fi
	[ "$(csrc)" = $w ] || { say "the client is not on $1: $(cat $G/swap.txt)"; return 1; }
	say "arm $1: client nfs $(csrc), sunrpc $($SSHC cat /sys/module/sunrpc/srcversion), batching read $($SSHC cat /sys/module/nfs/parameters/direct_read_batching) write $($SSHC cat /sys/module/nfs/parameters/direct_write_batching)"
}
back() { arm B; say "client left on B; $(./settled.sh audit rest 2>&1 | tail -1)"; }
# 1. the trips on N
arm N || { back; exit 1; }
bash $R/trips264.sh $n > $G/trips.txt 2>&1
say "trips t2-r$n: $(head -1 $G/trips.txt | cut -c1-200)"
awk '/^@rpc_run_task:/ {t=$2} /^@rpc_async_schedule:/ {s=$2} /^@rpc_async_release:/ {r=$2} /^@client_read_calls:/ {c=$2}
	END {printf "a READ (%d READ calls, %d tasks): rpciod rpc_async_schedule %.2f, nfsiod rpc_async_release %.3f\n", c, t, c ? s / c : 0, c ? r / c : 0}' $L/t2-r$n/trips264.txt | while read l; do say "trips: $l"; done
n=$((n + 1))
# 2. IOPS
for a in B N N B N B B N; do
	arm $a || break
	./settled-iops.sh run ../FLAMEGRAPH/108-4k-randread/nfs4k.sh $n:96 > $G/t2-r$n.log 2>&1
	say "$a $(grep -E "t2-r$n 4k" $G/t2-r$n.log | tail -1 | sed 's/^[0-9:]* //' | cut -c1-230)"
	n=$((n + 1))
done
# 3. the passes on N
arm N || { back; exit 1; }
for pass in write read; do
	for try in 1 2; do
		./$pass-check.sh $n > $G/$pass-$n.log 2>&1
		v=$(grep -E 'PASS|RERUN|FAIL' $G/$pass-$n.log | tail -1)
		say "$pass pass t2-r$n: $(echo "$v" | sed 's/^[0-9:]* //' | cut -c1-200)"
		n=$((n + 1))
		[[ "$v" == *RERUN* ]] || break
	done
done
back
say "client264 all done"
