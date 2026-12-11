#!/bin/bash
# r545-217.sh: FLAMEGRAPH round 217 trimmed (Mike, 29 November: "yes,
# trim 217 to three READ passes only").  b545-217.sh was stopped after
# it had set the one-shot boot into build 545 and rebooted the client.
# This takes over from there: the client up on 545, both ports
# answering, 3CA0 loaded from /root/zc-ckern/HF/root/, the audit held to
# 545 (EXP_CLI_KERNEL), then three READ passes and nothing else.  Then
# the client on 545's updates/ again and rebooted into 554, its default,
# for the IOPS work, and the audit there.
cd /home/serviceadmin/snitm/kernel/linux/NFSD_TCP_WRITE_ZEROCOPY/xeu-rig || exit 1
. ./common.sh > /dev/null 2>&1
say() { echo "$(date +%T) $*"; }
K=7.3.3-16.hs.545.canary.el9.x86_64
NFSM='sunrpc nfsv3 nfsv4 nfs_layout_flexfiles rpcsec_gss_krb5 rpcrdma'
up() { local i; for i in $(seq 120); do timeout 8 $SSHC true 2> /dev/null && return 0; sleep 5; done; return 1; }
up || { say "the client did not come back"; exit 1; }
sleep 20
k=$($SSHC uname -r); say "client up: $k, $($SSHC uptime)"
[ "$k" = $K ] || { say "the client is not on build 545; stop"; exit 1; }
for a in 192.168.0.106 192.168.1.106; do say "ping $a: $(ping -c3 -W1 $a | tail -1)"; done
n=$(ls -d $L/t2-r[0-9]* 2>/dev/null | sed 's/.*t2-r//' | grep -E '^[0-9]+$' | sort -n | tail -1); N0=$((n + 1))
for i in $(seq $N0 $((N0 + 2))); do [ -e $L/t2-r$i ] && { say "t2-r$i exists"; exit 1; }; done
say "arm 3CA0: $($SSHC "NFSM='$NFSM' /root/zc-csunrpc/cswap131.sh /root/zc-ckern/HF/root/ 2>&1 | tail -1"); client nfs $($SSHC cat /sys/module/nfs/srcversion)"
[ "$($SSHC cat /sys/module/nfs/srcversion)" = 3CA0F76EBA5CA58A299C280 ] || { say "the client is not on 3CA0"; exit 1; }
export EXP_CLI_KERNEL=$K
./settled.sh audit rest > $L/b545-217-audit.txt 2>&1; say "$(tail -1 $L/b545-217-audit.txt)"; grep BAD $L/b545-217-audit.txt
grep -q 'the settled setting' $L/b545-217-audit.txt || { say "not at the settled setting; stop"; exit 1; }
G=$L/b545-217; mkdir -p $G
for n in $(seq $N0 $((N0 + 2))); do
	./read-check.sh $n > $G/t2-r$n.log 2>&1
	say "READ pass t2-r$n: $(grep 'read check' $G/t2-r$n.log | tail -1) | drives $(grep 'drives of' $G/t2-r$n.log | grep -oE 'reading [0-9.]+ to [0-9.]+' | paste -sd' ')"
done
say "client back on 545's updates/: $($SSHC "NFSM='$NFSM' /root/zc-csunrpc/cswap131.sh stock 2>&1 | tail -1")"
[ -z "$($SSHC 'findmnt -rn -t nfs,nfs4')" ] || { say "NFS is mounted on the client; not rebooting"; exit 1; }
$SSHC 'nohup systemctl reboot > /dev/null 2>&1 &'; say "client rebooting into 554"
for i in $(seq 60); do sleep 5; timeout 8 $SSHC true 2> /dev/null || break; done
up || { say "the client did not come back"; exit 1; }
sleep 20
say "client up: $($SSHC uname -r), nfs $($SSHC 'modinfo -F srcversion nfs')"
for a in 192.168.0.106 192.168.1.106; do say "ping $a: $(ping -c3 -W1 $a | tail -1)"; done
unset EXP_CLI_KERNEL
./settled.sh audit rest 2>&1 | tail -1
say "r545-217 all done"
