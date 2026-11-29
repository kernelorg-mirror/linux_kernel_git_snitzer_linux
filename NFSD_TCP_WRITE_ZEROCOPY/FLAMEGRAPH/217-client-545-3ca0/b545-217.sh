#!/bin/bash
# b545-217.sh: FLAMEGRAPH round 217 (Mike, 29 November: "yes, boot 545
# with 3CA0 on client after round 216").  Round 216 put 3CA0's modules on
# build 554 and its first READ pass read 79.69 GB/s, against 82.41 on
# build 545 with 3CA0 (t2-r1867).  So the client's own build 545 with
# 3CA0, t2-r1867's client exactly: a one-shot boot into 545
# (grub2-reboot; 554 stays the default), 3CA0 loaded from
# /root/zc-ckern/HF/root/ (built for 545; 545's updates/ holds BAEF and
# is not changed), the runs held to 545 with EXP_CLI_KERNEL.  Then the
# same runs as round 216: the WRITE pass, two READ passes and three IOPS
# runs at iodepth 96.  The client is left on 545 with its updates/
# (BAEF) after; a reboot brings back 554.  Waits for round 216 to end.
cd /home/serviceadmin/snitm/kernel/linux/NFSD_TCP_WRITE_ZEROCOPY/xeu-rig || exit 1
. ./common.sh > /dev/null 2>&1
say() { echo "$(date +%T) $*"; }
K=7.3.3-16.hs.545.canary.el9.x86_64
until grep -q 'c3ca0-216 all done' $L/c3ca0-216.out 2>/dev/null; do sleep 20; done
n=$(ls -d $L/t2-r[0-9]* 2>/dev/null | sed 's/.*t2-r//' | grep -E '^[0-9]+$' | sort -n | tail -1); N0=$((n + 1))
for i in $(seq $N0 $((N0 + 5))); do [ -e $L/t2-r$i ] && { say "t2-r$i exists"; exit 1; }; done
[ -z "$($SSHC 'findmnt -rn -t nfs,nfs4')" ] || { say "NFS is mounted on the client; stop"; exit 1; }
$SSHC "grub2-reboot 0f550c2d509a4f80a2e8140258f7d40d-$K && grub2-editenv list | grep -E 'saved_entry|next_entry'" | while read l; do say "client grub: $l"; done
$SSHC 'nohup systemctl reboot > /dev/null 2>&1 &' ; say "client rebooting"
for i in $(seq 60); do sleep 5; timeout 8 $SSHC true 2> /dev/null || break; done
for i in $(seq 120); do sleep 5; timeout 8 $SSHC true 2> /dev/null && break; done
sleep 20
k=$($SSHC uname -r); say "client up: $k, $($SSHC uptime)"
[ "$k" = $K ] || { say "the client is not on build 545; stop"; exit 1; }
for a in 192.168.0.106 192.168.1.106; do say "ping $a: $(ping -c3 -W1 $a | tail -1)"; done
NFSM='sunrpc nfsv3 nfsv4 nfs_layout_flexfiles rpcsec_gss_krb5 rpcrdma'
say "client at boot: nfs $($SSHC 'cat /sys/module/nfs/srcversion 2>/dev/null || modinfo -F srcversion nfs')"
say "arm 3CA0: $($SSHC "NFSM='$NFSM' /root/zc-csunrpc/cswap131.sh /root/zc-ckern/HF/root/ 2>&1 | tail -1"); client nfs $($SSHC cat /sys/module/nfs/srcversion)"
[ "$($SSHC cat /sys/module/nfs/srcversion)" = 3CA0F76EBA5CA58A299C280 ] || { say "the client is not on 3CA0"; exit 1; }
export EXP_CLI_KERNEL=$K
./settled.sh audit rest > $L/b545-217-audit.txt 2>&1; say "$(tail -1 $L/b545-217-audit.txt)"; grep BAD $L/b545-217-audit.txt
grep -q 'the settled setting' $L/b545-217-audit.txt || { say "not at the settled setting; stop"; exit 1; }
G=$L/b545-217; mkdir -p $G
cpu() { echo "$1" | awk -v n=$2 '{ for (i = 1; i <= NF; i++) { if ($i == "IOPS") m = $(i - 2); if ($i == "busy") { k++; if (k == 1) s = $(i + 1); if (k == 2) c = $(i + 1) } } sub("%", "", s); sub("%", "", c); printf "t2-r%s: server %.2f us, client %.2f us of CPU a READ\n", n, s / 100 * 64 / m, c / 100 * 48 / m }'; }
n=$N0
./write-check.sh $n > $G/t2-r$n.log 2>&1; say "WRITE pass t2-r$n: $(grep 'write check' $G/t2-r$n.log | tail -1)"; n=$((n + 1))
for k in 1 2; do
	./read-check.sh $n > $G/t2-r$n.log 2>&1
	say "READ pass t2-r$n: $(grep 'read check' $G/t2-r$n.log | tail -1) | drives $(grep 'drives of' $G/t2-r$n.log | grep -oE 'reading [0-9.]+ to [0-9.]+' | paste -sd' ')"; n=$((n + 1))
done
for k in 1 2 3; do
	./step.sh $G iops-$n ./settled-iops.sh run ../FLAMEGRAPH/108-4k-randread/nfs4k.sh $n:96 > $G/t2-r$n.log 2>&1
	line=$(grep -E "t2-r$n " $G/t2-r$n.log | tail -1); say "$(echo "$line" | cut -d' ' -f2-)"; say "$(cpu "$line" $n)"
	n=$((n + 1))
done
say "client back on 545's updates/: $($SSHC "NFSM='$NFSM' /root/zc-csunrpc/cswap131.sh stock 2>&1 | tail -1"); client nfs $($SSHC cat /sys/module/nfs/srcversion)"
./settled.sh audit rest 2>&1 | tail -1
say "b545-217 all done"
