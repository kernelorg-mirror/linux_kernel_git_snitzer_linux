#!/bin/bash
# force259.sh: FLAMEGRAPH round 259, the resend forced on the client 106
# (Mike, 3 December: "yes, build the forced-resend variant for 106 and
# run it"): x86, 4 KiB pages (a 256 KiB batch is 64 pages), by the real
# ports, where local259.sh forced it on tardis2 by loopback.  Waits for
# client259.sh's chain to end, then:
# 1. Builds /root/zc-ckern/H259F: H259's tree with force-resend.patch
#    (nfs.direct_commit_force_resend, a test build only), cbuild136.sh.
# 2. On it, direct_write_batching=1 and direct_commit_force_resend=1:
#    every COMMIT's verifier taken as changed, so every UNSTABLE batch is
#    sent again.  One export of tardis2's (/hs/nvme0/zc259f) mounted by
#    port a as the rig mounts (NFSv3, nconnect 12, wsize 256 KiB).  fio
#    crc32c writes on libaio and on io_uring with fixedbufs, 1 MiB and
#    8 MiB (each I/O UNSTABLE WRITEs and a COMMIT), the client's page
#    cache dropped, read back verified; bpftrace on the client counts the
#    WRITEs' bytes by stability and the reschedules: the bytes sent again
#    FILE_SYNC must be those sent UNSTABLE.  Then odirect259.py and
#    odirect250.py on the mount.
# 3. The client back on its updates/ (H258), the audit.
set -u
X=/home/serviceadmin/snitm/kernel/linux/NFSD_TCP_WRITE_ZEROCOPY/xeu-rig; cd "$X" || exit 1
. ./common.sh > /dev/null 2>&1
F=$X/../FLAMEGRAPH R=$F/259-write-batch G=$L/force-259; mkdir -p $G
say() { echo "$(date +%T) $*"; }
NFSM='sunrpc nfsv3 nfsv4 nfs_layout_flexfiles rpcsec_gss_krb5 rpcrdma'
until grep -q 'round259 chain done' $L/client259.log 2>/dev/null; do sleep 10; done
say "client259's chain is done; building H259F"
$SSHC 'cat > /root/zc-ckern/force-resend.patch' < $R/force-resend.patch
$SSHC 'set -e; cd /root/zc-ckern; rm -rf H259F; mkdir H259F; cd H259; cp -a fs net include COMMIT /root/zc-ckern/H259F/; cd ../H259F
	find . \( -name "*.o" -o -name "*.ko" -o -name ".*.cmd" -o -name "*.mod" -o -name "*.mod.c" -o -name Module.symvers -o -name modules.order \) -delete
	patch -p1 < ../force-resend.patch; sed -i "s/, FLAMEGRAPH round 259$/ + force-resend.patch (a test build only), FLAMEGRAPH round 259/" COMMIT
	cd ..; ./cbuild136.sh /root/zc-ckern/H259F 2>&1 | tail -2' > $G/build.txt 2>&1 || { say "build failed: $(tail -3 $G/build.txt)"; exit 1; }
k=$($SSHC uname -r)
FV=$($SSHC modinfo -F srcversion /root/zc-ckern/H259F/root/lib/modules/$k/updates/nfs.ko)
say "H259F built: nfs $FV; $(grep -h 'warnings:' $G/build.txt)"
$SSHC "NFSM='$NFSM' /root/zc-csunrpc/cswap131.sh /root/zc-ckern/H259F/root/ 2>&1 | tail -1" > $G/swap.txt
[ "$($SSHC cat /sys/module/nfs/srcversion)" = "$FV" ] || { say "the client is not on H259F"; exit 1; }
$SSHC 'echo 1 > /sys/module/nfs/parameters/direct_write_batching; echo 1 > /sys/module/nfs/parameters/direct_commit_force_resend'
say "arm F: client nfs $($SSHC cat /sys/module/nfs/srcversion), direct_write_batching $($SSHC cat /sys/module/nfs/parameters/direct_write_batching), direct_commit_force_resend $($SSHC cat /sys/module/nfs/parameters/direct_commit_force_resend)"
E=/hs/nvme0/zc259f M=/mnt/zc259f srv=${SRVP[a]} cli=${CLIP[a]}
$SSHC "dmesg" > $G/cdmesg.0
mkdir -p $E && chmod 777 $E
exportfs -o rw,sync,no_root_squash,insecure,no_subtree_check,fsid=9259 "$cli:$E" || exit 1
$SSHC "mkdir -p $M && mount -t nfs -o vers=3,nolock,proto=tcp,sec=sys,nconnect=12,wsize=262144 $srv:$E $M" || { say "mount failed"; exportfs -u "$cli:$E"; exit 1; }
say "mounted: $($SSHC "grep ' $M ' /proc/mounts | grep -o 'wsize=[0-9]*'")"
FO="--directory=$M --direct=1 --group_reporting --output-format=json"
BT='tracepoint:nfs:nfs_initiate_write { @bytes[args->stable] = sum(args->count); @writes[args->stable] = count(); } kprobe:nfs_direct_write_reschedule { @resched = count(); }'
ok=1
for eng in libaio "io_uring --fixedbufs=1"; do
	for bs in 1m 8m; do
		t=${eng%% *}-$bs j=$G/$t.json
		$SSHC "setsid timeout 900 bpftrace -q -e '$BT' < /dev/null > /tmp/force259-$t.bt 2>&1 & echo \$! > /tmp/force259.pid"
		sleep 4
		$SSHC "fio --name=f$bs --ioengine=$eng $FO --rw=randwrite --bs=$bs --size=1g --numjobs=4 --iodepth=16 --verify=crc32c --verify_fatal=1 --do_verify=0" > $j 2> $j.err; rc=$?
		$SSHC 'kill -INT $(cat /tmp/force259.pid); sleep 2'
		$SSHC "cat /tmp/force259-$t.bt" > $G/$t.bt
		$SSHC "sync; echo 3 > /proc/sys/vm/drop_caches"
		$SSHC "fio --name=f$bs --ioengine=$eng $FO --rw=randread --bs=$bs --size=1g --numjobs=4 --iodepth=16 --verify=crc32c --verify_fatal=1 --verify_only=1" > $j.r 2> $j.r.err; rc2=$?
		sum=$(awk '/^@bytes\[0\]:/ {u=$2} /^@bytes\[2\]:/ {s=$2} /^@writes\[0\]:/ {nu=$2} /^@writes\[2\]:/ {ns=$2} /^@resched:/ {r=$2}
			END {printf "UNSTABLE %d WRITEs %.3f GiB, FILE_SYNC %d WRITEs %.3f GiB, reschedules %d", nu, u / 2^30, ns, s / 2^30, r}' $G/$t.bt)
		same=$(awk '/^@bytes\[0\]:/ {u=$2} /^@bytes\[2\]:/ {s=$2} END {print (u > 0 && u == s) ? "whole" : "NOT whole"}' $G/$t.bt)
		say "F $eng $bs: write exit $rc, read verify exit $rc2; $sum: resent $same"
		[ $rc = 0 ] && [ $rc2 = 0 ] && [ "$same" = whole ] || ok=0
		$SSHC "rm -f $M/f$bs.*"
	done
done
for c in $R/odirect259.py $F/250-nfs-page-batch/odirect250.py; do
	$SSHC "cat > /root/zc-ckern/$(basename $c)" < $c
	out=$($SSHC "python3 /root/zc-ckern/$(basename $c) $M" 2>&1); rc=$?
	say "F $(echo "$out" | tail -1)"
	[ $rc = 0 ] || ok=0
done
$SSHC "umount $M"; exportfs -u "$cli:$E"; rm -rf $E
w=$($SSHC dmesg | diff $G/cdmesg.0 - | grep -c -E 'WARNING|BUG|Oops|Call Trace|RPC: .*error|not responding')
say "new kernel warnings on the client: $w"
[ "$w" = 0 ] || ok=0
$SSHC "NFSM='$NFSM' /root/zc-csunrpc/cswap131.sh stock 2>&1 | tail -1" > $G/swap-back.txt
say "client back: nfs $($SSHC cat /sys/module/nfs/srcversion); $(./settled.sh audit rest 2>&1 | tail -1)"
say "force259 $([ $ok = 1 ] && echo PASS || echo FAIL)"
