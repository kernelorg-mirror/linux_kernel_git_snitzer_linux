#!/bin/bash
# verify243.sh <n>: FLAMEGRAPH round 243, integrity at the GSO size the
# ports have (EXP_GSO_MAX, set by the caller's settled.sh apply).  Round
# 205's stage1-verify.sh without svc_reply_tx_volatile: both ports, all
# eight drives, NFSv3 at the settled nconnect, rsize 256 KiB; fio writes
# 2 GiB a job, four jobs a mount, with crc32c verify headers, then reads
# them back with verify_only twice: once clean, once with netem dropping
# LOSS of the server's transmits on both ports for LOSS_S, so that large
# skbs are retransmitted and cut again.  It passes with no verify error
# in either read and no new kernel warning.  The ports' bytes a TSO skb
# (xeu's ring_*_tx_tso, tx_bytes) over the clean read show the size in
# use.  Risky steps through step.sh.
set -u
N=${1:?verify243.sh <run number>}
X=/home/serviceadmin/snitm/kernel/linux/NFSD_TCP_WRITE_ZEROCOPY/xeu-rig; cd "$X" || exit 1
. ./common.sh > /dev/null 2>&1
O=$L/t2-r$N; mkdir -p $O || exit 1
LOSS=${LOSS:-0.05%}; LOSS_S=${LOSS_S:-5}
st() { ./step.sh $O "$@"; }
say() { echo "$(date +%T) $*" | tee -a $O/verify.txt; }
warns() { dmesg | sed -n "/zc-step $N-start: start/,\$p" | grep -E 'WARNING:|BUG:|Oops' | grep -vc 'netpoll.c'; }
retrans() { nstat -az TcpRetransSegs | awk '/TcpRetransSegs/ {print $2}'; }
tso() { local t=0 b=0 d; for d in ${PDEVS[a]} ${PDEVS[b]}; do
		t=$((t + $(ethtool -S $d | awk '/ring_[0-9]+_tx_tso:/ {s += $2} END {print s + 0}')))
		b=$((b + $(cat /sys/class/net/$d/statistics/tx_bytes))); done; echo "$t $b"; }

client_free || exit 1
[ "$(ss -Htn state established '( sport = :2049 )' | wc -l)" = 0 ] || { echo "a client is connected"; exit 1; }
[ "$(cat /sys/kernel/kexec_crash_loaded)" = 1 ] || { echo "kdump not armed"; exit 1; }
./settled.sh apply > $O/apply.txt 2>&1 || { grep -E 'BAD|FAILED' $O/apply.txt | head; exit 1; }
tail -1 $O/apply.txt | grep -qE 'the settled setting|as the run asks' || { tail -3 $O/apply.txt; exit 1; }
: > $O/verify.txt
st $N-start true
say "run t2-r$N: xeu $(cat /sys/module/xeu/srcversion), sunrpc $(cat /sys/module/sunrpc/srcversion), GSO $(ip -d link show ${PDEVS[a]} | grep -oE 'gso_ipv4_max_size [0-9]+'), loss $LOSS for ${LOSS_S}s"

declare -A FS=([a]="${PFS[a]}" [b]="${PFS[b]}") FSID=([a]=7701 [b]=7702)
MNTS=""
teardown() {
	for d in ${PDEVS[a]} ${PDEVS[b]}; do tc qdisc show dev $d | grep -q netem && st $N-netem-off-$d ./settled.sh srvq $d; done
	$SSHC "rm -f /mnt/v243-*/v243-* 2>/dev/null; for m in /mnt/v243-*; do umount -f \$m 2>/dev/null; done"
	for p in a b; do for fs in ${FS[$p]}; do exportfs -u "${CLIP[$p]}:$fs/zcbudget" 2>/dev/null; done; done
}
for p in a b; do
	i=0
	for fs in ${FS[$p]}; do
		i=$((i + 1))
		mountpoint -q $fs || { say "$fs is not mounted"; teardown; exit 1; }
		mkdir -p $fs/zcbudget; chmod 777 $fs/zcbudget
		exportfs -o rw,sync,no_root_squash,insecure,no_subtree_check,fsid=${FSID[$p]}$i "${CLIP[$p]}:$fs/zcbudget" || { teardown; exit 1; }
		m=/mnt/v243-$p$i
		$SSHC "mkdir -p $m && mount -t nfs -o vers=3,nolock,proto=tcp,sec=sys,nconnect=$TWO_NCONN,rsize=262144,wsize=1048576 ${SRVP[$p]}:$fs/zcbudget $m" ||
			{ say "mount of $fs failed"; teardown; exit 1; }
		MNTS="$MNTS $m"
	done
done
say "mounted:$MNTS; $(ss -Htn state established '( sport = :2049 )' | wc -l) connections"

J=""
for m in $MNTS; do for k in 1 2 3 4; do J="$J --name=$(basename $m)-$k --filename=$m/v243-$k"; done; done
F="fio --ioengine=libaio --direct=1 --bs=1M --iodepth=16 --size=2G --rw=write --verify=crc32c --verify_state_save=0 --verify_fatal=0 --group_reporting"
fiorun() {	# name, extra options: fio on the client, waited on by its PID
	local name=$1; shift
	$SSHC "$F $* $J" > $O/$name.out 2>&1 &
	local pid=$!
	wait $pid; local rc=$?
	local e; e=$(grep -cE 'verify: bad|bad magic|crc32c: verify failed|err= *[1-9]' $O/$name.out)
	say "$name: fio rc=$rc, verify errors $e, $(grep -m1 -E '^ *(READ|WRITE):' $O/$name.out | sed 's/^ *//' | cut -c1-80)"
	return $rc
}
fiorun write --do_verify=0
read t0 b0 <<< "$(tso)"
fiorun read-clean --verify_only=1 --loops=10
read t1 b1 <<< "$(tso)"
say "clean read: TSO skbs $((t1 - t0)), bytes a TSO skb at most $(( (t1 - t0) > 0 ? (b1 - b0) / (t1 - t0) : 0 )) (tx_bytes over them, small skbs included)"

r0=$(retrans)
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
say "read-loss: fio rc=$rc, verify errors $e, retransmitted segments +$(( $(retrans) - r0 )), $(grep -m1 -E '^ *READ:' $O/read-loss.out | sed 's/^ *//' | cut -c1-80)"
teardown
./settled.sh apply > $O/apply-end.txt 2>&1
say "kernel warnings since the first step: $(warns); $(tail -1 $O/apply-end.txt)"
say "verify243 done"
