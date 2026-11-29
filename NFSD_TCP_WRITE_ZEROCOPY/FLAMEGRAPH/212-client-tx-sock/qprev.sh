#!/bin/bash
# qprev.sh: FLAMEGRAPH round 212.  Why the receiving worker's queue_lock
# acquisitions cost about 17 ns each on B and about 90 under ->read_sock
# (R), at about the same count a reply (t2-r1895, r1896).  For B and then
# R, one settled-iops.sh run of nfs4k.sh at iodepth 96 (t2-r1897, r1898),
# and from the load's eighth second 4 s of qprev.bt on the client: at
# each receive-side lookup and completion, whether the transport's last
# probed queue_lock user ran on the same CPU, which function it was, and
# how long before.  The probes cost the runs their rate: the IOPS are not
# results.  The client back on B after.  Into $L/t2-r<n>/qprev.txt.
cd /home/serviceadmin/snitm/kernel/linux/NFSD_TCP_WRITE_ZEROCOPY/xeu-rig || exit 1
. ./common.sh > /dev/null 2>&1
P=../FLAMEGRAPH/212-client-tx-sock; G=/var/tmp/zc-run-logs/qprev-212; mkdir -p $G
say() { echo "$(date +%T) $*"; }
for n in 1897 1898; do [ -e $L/t2-r$n ] && { say "t2-r$n exists"; exit 1; }; done
NFSM='sunrpc nfsv3 nfsv4 nfs_layout_flexfiles rpcsec_gss_krb5 rpcrdma'
arm() { case $1 in B) r=stock ;; R) r=/root/zc-ckern/HR/root/ ;; esac
	say "arm $1: $($SSHC "NFSM='$NFSM' /root/zc-csunrpc/cswap131.sh $r 2>&1 | tail -1"); client sunrpc $($SSHC cat /sys/module/sunrpc/srcversion)"; }
for x in 1897:B 1898:R; do
	n=${x%:*}; a=${x#*:}; O=$L/t2-r$n
	arm $a
	mkdir -p $O
	(
		W=$O/run/wire-sec.tsv
		for i in $(seq 1500); do [ -f $W ] && [ $(wc -l < $W) -ge 8 ] && break; sleep 0.2; done
		$SSHC "bpftrace -q -" < $P/qprev.bt > $O/qprev.txt 2>&1
	) &
	./step.sh $G qprev-$n ./settled-iops.sh run ../FLAMEGRAPH/108-4k-randread/nfs4k.sh $n:96 > $G/t2-r$n.log 2>&1
	wait
	say "$(grep -E "t2-r$n " $G/t2-r$n.log | tail -1 | cut -d' ' -f2-)"
	say "arm $a qprev: $(grep -c '^@prev' $O/qprev.txt) prev keys"
done
arm B
./settled.sh audit rest 2>&1 | tail -1
say "qprev all done"
