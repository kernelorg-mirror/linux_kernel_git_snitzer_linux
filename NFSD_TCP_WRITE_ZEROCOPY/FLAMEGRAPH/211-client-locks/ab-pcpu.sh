#!/bin/bash
# ab-pcpu.sh: FLAMEGRAPH round 211, part 1, the transport's CPU placement
# (Mike, 28 November: "try the transport's CPU placement first").  B: the
# client's updates/ stack as settled, sunrpc.nconnect_percpu=N (a job's
# READs round-robin over its mount's 12 connections).  P: the same
# modules with nconnect_percpu=Y (each CPU sends on a connection of its
# own; round 136 measured it only for WRITEs), set by a client
# /etc/modprobe.d/zc-211-pcpu.conf that is removed after.  4 KiB random
# READs at iodepth 96, B P B P (t2-r1872 to r1875), then a client profile
# on P (r1876); the client back on B after.
cd /home/serviceadmin/snitm/kernel/linux/NFSD_TCP_WRITE_ZEROCOPY/xeu-rig || exit 1
. ./common.sh > /dev/null 2>&1
G=/var/tmp/zc-run-logs/ab-pcpu-211; mkdir -p $G
say() { echo "$(date +%T) $*"; }
for n in $(seq 1872 1876); do [ -e $L/t2-r$n ] && { say "t2-r$n exists"; exit 1; }; done
NFSM='sunrpc nfsv3 nfsv4 nfs_layout_flexfiles rpcsec_gss_krb5 rpcrdma'
C=/etc/modprobe.d/zc-211-pcpu.conf
arm() {
	case $1 in
	B) $SSHC "rm -f $C"; unset EXP_CLI_MOD ;;
	P) $SSHC "echo 'options sunrpc nconnect_percpu=Y' > $C"; export EXP_CLI_MOD="sunrpc/nconnect_percpu=Y" ;;
	esac
	say "arm $1: $($SSHC "NFSM='$NFSM' /root/zc-csunrpc/cswap131.sh stock 2>&1 | tail -1"); client nconnect_percpu $($SSHC cat /sys/module/sunrpc/parameters/nconnect_percpu) nfs $($SSHC cat /sys/module/nfs/srcversion)"
}
trap '$SSHC "rm -f $C"' EXIT
cpu() { echo "$1" | awk -v n=$2 -v a=$3 '{ for (i = 1; i <= NF; i++) { if ($i == "IOPS") m = $(i - 2); if ($i == "busy") { k++; if (k == 1) s = $(i + 1); if (k == 2) c = $(i + 1) } } sub("%", "", s); sub("%", "", c); printf "t2-r%s arm %s: server %.2f us, client %.2f us of CPU a READ\n", n, a, s / 100 * 64 / m, c / 100 * 48 / m }'; }
for x in 1872:B 1873:P 1874:B 1875:P; do
	n=${x%:*}; a=${x#*:}
	arm $a
	./step.sh $G pcpu-$n ./settled-iops.sh run ../FLAMEGRAPH/108-4k-randread/nfs4k.sh $n:96 > $G/t2-r$n.log 2>&1
	line=$(grep -E "t2-r$n " $G/t2-r$n.log | tail -1); say "$(echo "$line" | cut -d' ' -f2-)"; cpu "$line" $n $a
done
./step.sh $G pcpu-prof-1876 ../FLAMEGRAPH/161-client-cost/profile-client.sh 1876 > $G/t2-r1876.log 2>&1
line=$(grep -E "t2-r1876 " $G/t2-r1876.log | tail -1); say "P: the client profile: $(echo "$line" | cut -d' ' -f2-)"; cpu "$line" 1876 P
arm B
./settled.sh audit rest 2>&1 | tail -1
say "ab-pcpu all done"
