#!/bin/bash
# c2c-rs.sh: FLAMEGRAPH round 212 (Mike, 29 November: "Keep b171560bd0e01
# for now, but revisit how to address the additional locking that
# 1da5adfe9811c was meant to.  Since your analysis was wrong, do
# better").  For B (the client's updates/ stack, cswap131.sh stock) and
# then R (/root/zc-ckern/HR, b171560bd0e01), one settled-iops.sh run of
# nfs4k.sh at iodepth 96 each (t2-r1895, r1896), and from the load's
# eighth second: 4 s of qlock.bt (how often the receive path takes
# queue_lock, a reply), then 4 s of perf c2c record -a on the client,
# reported while that arm's modules are loaded (top of the shared cache
# line table and each line's offsets, by function).  The probes and
# c2c cost the runs some of their rate: their IOPS are not results.
# The client back on B after.  Into $L/t2-r<n>/: qlock.txt, c2c.txt.
cd /home/serviceadmin/snitm/kernel/linux/NFSD_TCP_WRITE_ZEROCOPY/xeu-rig || exit 1
. ./common.sh > /dev/null 2>&1
P=../FLAMEGRAPH/212-client-tx-sock; G=/var/tmp/zc-run-logs/c2c-rs-212; mkdir -p $G
say() { echo "$(date +%T) $*"; }
for n in 1895 1896; do [ -e $L/t2-r$n ] && { say "t2-r$n exists"; exit 1; }; done
NFSM='sunrpc nfsv3 nfsv4 nfs_layout_flexfiles rpcsec_gss_krb5 rpcrdma'
arm() { case $1 in B) r=stock ;; R) r=/root/zc-ckern/HR/root/ ;; esac
	say "arm $1: $($SSHC "NFSM='$NFSM' /root/zc-csunrpc/cswap131.sh $r 2>&1 | tail -1"); client sunrpc $($SSHC cat /sys/module/sunrpc/srcversion)"; }
for x in 1895:B 1896:R; do
	n=${x%:*}; a=${x#*:}; O=$L/t2-r$n
	arm $a
	mkdir -p $O
	(
		W=$O/run/wire-sec.tsv
		for i in $(seq 1500); do [ -f $W ] && [ $(wc -l < $W) -ge 8 ] && break; sleep 0.2; done
		$SSHC "bpftrace -q -" < $P/qlock.bt > $O/qlock.txt 2>&1
		$SSHC "perf c2c record -a -o /dev/shm/zc-c2c-$n.data -- sleep 4 > /dev/null 2>&1"
	) &
	./step.sh $G c2c-$n ./settled-iops.sh run ../FLAMEGRAPH/108-4k-randread/nfs4k.sh $n:96 > $G/t2-r$n.log 2>&1
	wait
	$SSHC "perf c2c report -i /dev/shm/zc-c2c-$n.data --stdio -NN --full-symbols 2>/dev/null | head -700" > $O/c2c.txt
	say "$(grep -E "t2-r$n " $G/t2-r$n.log | tail -1 | cut -d' ' -f2-)"
	say "arm $a qlock: $(grep -E '^@' $O/qlock.txt | tr -s ' ' | tr '\n' ' ')"
	say "arm $a c2c: $(wc -l < $O/c2c.txt) report lines"
done
arm B
./settled.sh audit rest 2>&1 | tail -1
say "c2c-rs all done"
