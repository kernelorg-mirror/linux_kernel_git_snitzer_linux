#!/bin/bash
# ab-gen2.sh: FLAMEGRAPH round 208, step 2 (Mike, 28 November: "yes, build
# ab-gen.sh was stopped while t2-r1859 (B) ran; this waits for it and goes on.
# the generation counter A/B").  B: the client's updates/ stack
# (0474c66d0e5fc + ac8e88107b21d, nfs 3CA0F76EBA5CA58A299C280,
# cswap131.sh stock).  G: the same with the test-only 48b36df7fc69e
# ("DROP: NFS: read the attribute generation counter at an RPC's start"),
# /root/zc-ckern/HG, nfs 5A86BE09FD1E98B19868C34, the other 16 modules
# B's.  4 KiB random READs at iodepth 96, B G B G (t2-r1859 to
# r1862; Mike: "only do 4 IOPS runs, 2 A/B"); then on G a client profile (r1863) to see nfs_fattr_init's
# share; the client back on B after.  G is never installed.
cd /home/serviceadmin/snitm/kernel/linux/NFSD_TCP_WRITE_ZEROCOPY/xeu-rig || exit 1
. ./common.sh > /dev/null 2>&1
G=/var/tmp/zc-run-logs/ab-gen-208; mkdir -p $G
say() { echo "$(date +%T) $*"; }
for n in $(seq 1860 1863); do [ -e $L/t2-r$n ] && { say "t2-r$n exists"; exit 1; }; done
NFSM='sunrpc nfsv3 nfsv4 nfs_layout_flexfiles rpcsec_gss_krb5 rpcrdma'
arm() { case $1 in B) r=stock ;; G) r=/root/zc-ckern/HG/root/ ;; esac
	say "arm $1: $($SSHC "NFSM='$NFSM' /root/zc-csunrpc/cswap131.sh $r 2>&1 | tail -1"); client nfs $($SSHC cat /sys/module/nfs/srcversion)"; }
cpu() { echo "$1" | awk -v n=$2 -v a=$3 '{ for (i = 1; i <= NF; i++) { if ($i == "IOPS") m = $(i - 2); if ($i == "busy") { k++; if (k == 1) s = $(i + 1); if (k == 2) c = $(i + 1) } } sub("%", "", s); sub("%", "", c); printf "t2-r%s arm %s: server %.2f us, client %.2f us of CPU a READ\n", n, a, s / 100 * 64 / m, c / 100 * 48 / m }'; }
io() {
	./step.sh $G gen-$1 ./settled-iops.sh run ../FLAMEGRAPH/108-4k-randread/nfs4k.sh $1:96 > $G/t2-r$1.log 2>&1
	line=$(grep -E "t2-r$1 " $G/t2-r$1.log | tail -1)
	say "$(echo "$line" | cut -d' ' -f2-)"
	cpu "$line" $1 $2
}
until grep -q "gen-1859: done" $G/steps.log; do sleep 10; done
line=$(grep -E "t2-r1859 " $G/t2-r1859.log | tail -1); say "$(echo "$line" | cut -d" " -f2-)"; cpu "$line" 1859 B
for x in 1860:G 1861:B 1862:G; do
	n=${x%:*}; a=${x#*:}
	arm $a; io $n $a
done
./step.sh $G gen-prof-1863 ../FLAMEGRAPH/161-client-cost/profile-client.sh 1863 > $G/t2-r1863.log 2>&1
line=$(grep -E "t2-r1863 " $G/t2-r1863.log | tail -1)
say "G: the client profile: $(echo "$line" | cut -d' ' -f2-)"
cpu "$line" 1863 G
say "G: nfs_fattr_init, us a READ: $(grep -E 'nfs_fattr_init|nfs_pgheader_init' $L/t2-r1863/cleaf-*.txt 2>/dev/null | head -4 | tr '\n' ' ')"
arm B
./settled.sh audit rest 2>&1 | tail -1
say "ab-gen all done"
