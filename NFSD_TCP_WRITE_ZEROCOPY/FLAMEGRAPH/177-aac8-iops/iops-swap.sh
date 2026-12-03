#!/bin/bash
# iops-swap.sh: FLAMEGRAPH round 177, plain IOPS runs with each port's
# second and fourth filesystems swapped (Mike, 22 November: "look at
# what the two .234 mounts have in common, switch .234 order with
# .232?").  In t2-r1412 to r1419 the fourth mount of each port
# (/hs/nvme3 from 192.168.1.234, /hs/nvme7 from 192.168.0.234) never
# batched.  Here port a mounts /hs/nvme0 /hs/nvme3 /hs/nvme2 /hs/nvme1
# and b /hs/nvme4 /hs/nvme7 /hs/nvme6 /hs/nvme5 (nfs4k.sh's NFS4K_FS_A
# and NFS4K_FS_B), so nvme3 and nvme7 are mounted second, from .232,
# in the second fio section, and nvme1 and nvme5 fourth, from .234.
# If .234 still never batches, it is the place; if nvme3 and nvme7 do
# not batch at .232, it is the drives.  On the running sunrpc
# B350AFBFD6369962FC33880 (per-connection drain counts) and nfsd FDC9,
# nothing built or swapped.  Round 174's iops.sh for t2-r1420 to r1422,
# rtc_stats copied into $L/t2-r<n>/conn/ at the load's fourth, eighth
# and sixteenth seconds (rtc-s4, rtc-s8, rtc-s16.txt).
set -u
X=/home/serviceadmin/snitm/kernel/linux/NFSD_TCP_WRITE_ZEROCOPY/xeu-rig; cd "$X" || exit 1
. ./common.sh > /dev/null 2>&1
SV=B350AFBFD6369962FC33880 NSV=FDC929E3275B75DD934AAAC
RS=/sys/kernel/debug/nfsd/rtc_stats
export NFS4K_FS_A="/hs/nvme0 /hs/nvme3 /hs/nvme2 /hs/nvme1" NFS4K_FS_B="/hs/nvme4 /hs/nvme7 /hs/nvme6 /hs/nvme5"
say() { echo "$(date +%T) $*"; }
for n in 1420 1421 1422; do [ -e $L/t2-r$n ] && { say "t2-r$n exists"; exit 1; }; done
[ "$(cat /sys/kernel/kexec_crash_loaded)" = 1 ] || { say "kdump not armed"; exit 1; }
[ "$(ss -Htn state established '( sport = :2049 )' | wc -l)" = 0 ] || { say "a client is connected"; exit 1; }
[ "$(cat /sys/module/sunrpc/srcversion)" = $SV ] && [ "$(cat /sys/module/nfsd/srcversion)" = $NSV ] ||
	{ say "running sunrpc $(cat /sys/module/sunrpc/srcversion), nfsd $(cat /sys/module/nfsd/srcversion)"; exit 1; }
say "sunrpc $SV, nfsd $NSV, a: $NFS4K_FS_A, b: $NFS4K_FS_B; $(./settled.sh audit rest 2>&1 | tail -1)"
waitsec() { local W=$1 s=$2 i; for i in $(seq 3000); do [ -f $W ] && [ $(wc -l < $W) -ge $s ] && return 0; sleep 0.2; done; return 1; }
sampler() {	# sampler <n>
	local O=$L/t2-r$1 W=$L/t2-r$1/run/wire-sec.tsv
	waitsec $W 4 || return; mkdir -p $O/conn; cat $RS > $O/conn/rtc-s4.txt
	waitsec $W 8 && cat $RS > $O/conn/rtc-s8.txt
	waitsec $W 16 && cat $RS > $O/conn/rtc-s16.txt
}
for n in 1420 1421 1422; do
	sampler $n & sp=$!
	../FLAMEGRAPH/174-kernel-ee747d2/iops.sh $n
	wait $sp
	echo "  $(grep 'mounted from' $L/t2-r$n/run/geometry.txt | sed 's/ mounted from /@/' | paste -sd' ')"
done
say "after: sunrpc $(cat /sys/module/sunrpc/srcversion), nfsd $(cat /sys/module/nfsd/srcversion); $(./settled.sh audit rest 2>&1 | tail -1)"
say "iops-swap all done"
