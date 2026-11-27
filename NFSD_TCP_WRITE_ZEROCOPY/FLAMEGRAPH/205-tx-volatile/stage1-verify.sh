#!/bin/bash
# stage1-verify.sh <n>: FLAMEGRAPH round 205, stage 1 step 3, integrity
# at svc_reply_tx_volatile Y.  The parameter is read as a connection is
# accepted, so it is set before the client mounts.  Both ports, all
# eight drives, NFSv3 at the settled nconnect, rsize 256 KiB: fio writes
# 2 GiB a job, four jobs a mount, with crc32c verify headers (every 1 MiB
# block carries its file's offset and a checksum, so a reply page reused
# with another block's bytes is a verify error), then reads them back
# with verify_only twice: once clean, once with netem dropping a fraction
# of a percent of the server's transmits on both ports for 5 s, which
# also drops before the device and so resets each connection that would
# have retransmitted (TCPTxVolatileLost).  It passes with no verify
# error, TCPTxVolatileLost above 0 in the lossy read and the client's
# connect counts up, and no new kernel warning.  Then N again and the
# settled qdisc back.  Risky steps through step.sh.  LOSS and LOSS_S
# override.
set -u
N=${1:?stage1-verify.sh <run number>}
X=/home/serviceadmin/snitm/kernel/linux/NFSD_TCP_WRITE_ZEROCOPY/xeu-rig; cd "$X" || exit 1
. ./common.sh > /dev/null 2>&1
O=$L/t2-r$N; mkdir -p $O || exit 1
LOSS=${LOSS:-0.05%}; LOSS_S=${LOSS_S:-5}
P=/sys/module/sunrpc/parameters
st() { ./step.sh $O "$@"; }
say() { echo "$(date +%T) $*" | tee -a $O/verify.txt; }
lost() { nstat -az TcpExtTCPTxVolatileLost | awk '/TCPTxVolatileLost/ {print $2}'; }
vstats() { cat $P/svc_reply_tx_volatile_stats; }
connects() {	# the client's connect counts: field 5 of "xprt:<tab>tcp ..."
	$SSHC "awk '\$1 == \"xprt:\" && \$2 == \"tcp\" {c += \$5} END {print c + 0}' /proc/self/mountstats"
}
passive() { nstat -az TcpPassiveOpens | awk '/TcpPassiveOpens/ {print $2}'; }
warns() { dmesg | sed -n "/zc-step $N-volatile-on: start/,\$p" | grep -cE 'WARNING:|BUG:|Oops'; }

client_free || exit 1
[ "$(ss -Htn state established '( sport = :2049 )' | wc -l)" = 0 ] || { echo "a client is connected"; exit 1; }
[ "$(cat /sys/kernel/kexec_crash_loaded)" = 1 ] || { echo "kdump not armed"; exit 1; }
./settled.sh apply > $O/apply.txt 2>&1 || { grep -E 'BAD|FAILED' $O/apply.txt | head; exit 1; }
tail -1 $O/apply.txt | grep -q 'the settled setting' || { tail -3 $O/apply.txt; exit 1; }
: > $O/verify.txt
say "run t2-r$N: sunrpc $(cat /sys/module/sunrpc/srcversion), nfsd $(cat /sys/module/nfsd/srcversion), loss $LOSS for ${LOSS_S}s"

declare -A FS=([a]="${PFS[a]}" [b]="${PFS[b]}") FSID=([a]=7701 [b]=7702)
MNTS=""
teardown() {
	for d in ${PDEVS[a]} ${PDEVS[b]}; do tc qdisc show dev $d | grep -q netem && st $N-netem-off-$d ./settled.sh srvq $d; done
	$SSHC "rm -f /mnt/v205-*/v205-* 2>/dev/null; for m in /mnt/v205-*; do umount -f \$m 2>/dev/null; done"
	for p in a b; do for fs in ${FS[$p]}; do exportfs -u "${CLIP[$p]}:$fs/zcbudget" 2>/dev/null; done; done
	st $N-volatile-off sh -c "echo N > $P/svc_reply_tx_volatile"
}
st $N-volatile-on sh -c "echo Y > $P/svc_reply_tx_volatile" || exit 1
say "svc_reply_tx_volatile $(cat $P/svc_reply_tx_volatile), recycle $(cat $P/svc_reply_recycle)"
for p in a b; do
	i=0
	for fs in ${FS[$p]}; do
		i=$((i + 1))
		mountpoint -q $fs || { say "$fs is not mounted"; teardown; exit 1; }
		mkdir -p $fs/zcbudget; chmod 777 $fs/zcbudget
		exportfs -o rw,sync,no_root_squash,insecure,no_subtree_check,fsid=${FSID[$p]}$i "${CLIP[$p]}:$fs/zcbudget" || { teardown; exit 1; }
		m=/mnt/v205-$p$i
		$SSHC "mkdir -p $m && mount -t nfs -o vers=3,nolock,proto=tcp,sec=sys,nconnect=$TWO_NCONN,rsize=262144,wsize=1048576 ${SRVP[$p]}:$fs/zcbudget $m" ||
			{ say "mount of $fs failed"; teardown; exit 1; }
		MNTS="$MNTS $m"
	done
done
say "mounted:$MNTS; $(ss -Htn state established '( sport = :2049 )' | wc -l) connections"

# One job file: four jobs a mount, each its own 2 GiB file.
J=""
for m in $MNTS; do for k in 1 2 3 4; do J="$J --name=$(basename $m)-$k --filename=$m/v205-$k"; done; done
F="fio --ioengine=libaio --direct=1 --bs=1M --iodepth=16 --size=2G --rw=write --verify=crc32c --verify_state_save=0 --verify_fatal=0 --group_reporting"
fiorun() {	# name, extra options: fio on the client, waited on by its PID
	local name=$1; shift
	$SSHC "$F $* $J" > $O/$name.out 2>&1 &
	local pid=$!
	echo $pid > $O/$name.pid
	wait $pid; local rc=$?
	local e; e=$(grep -cE 'verify: bad|bad magic|crc32c: verify failed|err= *[1-9]' $O/$name.out)
	say "$name: fio rc=$rc, verify errors $e, $(grep -m1 -E '^ *(READ|WRITE):' $O/$name.out | sed 's/^ *//' | cut -c1-80)"
	return $rc
}
c0=$(connects); l0=$(lost); p0=$(passive)
say "before: TCPTxVolatileLost $l0, client connects $c0, $(vstats)"
fiorun write --do_verify=0
say "after write: TCPTxVolatileLost $(lost), $(vstats)"
fiorun read-clean --verify_only=1 --loops=10
c1=$(connects); l1=$(lost)
say "after clean read: TCPTxVolatileLost $l1, client connects $c1, $(vstats)"

# The lossy read: netem on both ports' transmits from 3 s in, for LOSS_S.
$SSHC "$F --verify_only=1 --loops=10 $J" > $O/read-loss.out 2>&1 &
fpid=$!
sleep 3
for d in ${PDEVS[a]} ${PDEVS[b]}; do st $N-netem-on-$d tc qdisc replace dev $d root netem loss $LOSS limit 100000; done
say "netem loss $LOSS on ${PDEVS[a]} ${PDEVS[b]}"
sleep $LOSS_S
for d in ${PDEVS[a]} ${PDEVS[b]}; do st $N-netem-off-$d ./settled.sh srvq $d; done
say "netem off; $(tc qdisc show dev ${PDEVS[a]} | head -1)"
wait $fpid; rc=$?
e=$(grep -cE 'verify: bad|bad magic|crc32c: verify failed|err= *[1-9]' $O/read-loss.out)
say "read-loss: fio rc=$rc, verify errors $e, $(grep -m1 -E '^ *READ:' $O/read-loss.out | sed 's/^ *//' | cut -c1-80)"
c2=$(connects); l2=$(lost); p2=$(passive)
say "after lossy read: TCPTxVolatileLost $l2 (+$((l2 - l1))), client connects $c2 (+$((c2 - c1))), connections accepted +$((p2 - p0)), $(vstats)"
nstat -az > $O/nstat-end.txt
teardown
./settled.sh apply > $O/apply-end.txt 2>&1
say "kernel warnings since the first step: $(warns); $(tail -1 $O/apply-end.txt)"
say "stage1-verify done"
