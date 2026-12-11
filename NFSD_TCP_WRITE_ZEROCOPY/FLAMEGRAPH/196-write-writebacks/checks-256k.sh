#!/bin/bash
# checks-256k.sh: FLAMEGRAPH round 196, step 4 (Mike, 26 November: "yes,
# run the READ pass and write checks at 256K").  On EF5C at the settled
# setting, with the client's wsize at 256 KiB and the window at 20 (step
# 3's B, passed to twoport.sh as WSIZE= and TARGET_WINDOW=, common.sh
# unchanged): one read-check.sh pass (t2-r1698; the rsize is not moved,
# so it should read as before), then three plain write-check.sh passes
# (t2-r1699 to r1701).  Each prints its verdict, the geometry it ran
# and the rings' tail drops.
set -u
X=/home/serviceadmin/snitm/kernel/linux/NFSD_TCP_WRITE_ZEROCOPY/xeu-rig; cd "$X" || exit 1
. ./common.sh > /dev/null 2>&1
say() { echo "$(date +%T) $*"; }
for n in 1698 1699 1700 1701; do [ -e $L/t2-r$n ] && { say "t2-r$n exists"; exit 1; }; done
[ "$(cat /sys/kernel/kexec_crash_loaded)" = 1 ] || { say "kdump not armed"; exit 1; }
[ "$(ss -Htn state established '( sport = :2049 )' | wc -l)" = 0 ] || { say "a client is connected"; exit 1; }
[ "$(cat /sys/module/sunrpc/srcversion)" = EF5C4F276ACB7ADF5A4CCA3 ] || { say "sunrpc is not EF5C"; exit 1; }
./settled.sh audit rest 2>&1 | tail -1 | grep -q 'the settled setting' || { say "not settled"; exit 1; }
export WSIZE=262144 TARGET_WINDOW=20
for r in 1698:read 1699:write 1700:write 1701:write; do
	IFS=: read -r n k <<< "$r"
	./$k-check.sh $n 2>&1 | grep -E 'check:' | tail -1
	O=$L/t2-r$n
	say "t2-r$n: geometry: $(grep -oE 'rsize [0-9]+ wsize [0-9]+' $O/run/geometry.txt | head -1), $(grep -oE 'window [0-9]+' $O/run/geometry.txt | head -1)"
	say "t2-r$n: $(grep -h '^rings of' $O/run/summary.txt | grep -oE 'drops tail [0-9]+' | awk '{s += $3; if ($3 > m) m = $3} END {printf "tail drops %d, the most on a ring %d", s, m}')"
	[ $k = write ] && say "t2-r$n: $(grep -m1 'region pages in use, sampled' $O/run/summary.txt | sed 's/.*lower bound of the peak): /region in use: /')"
done
./settled.sh audit rest 2>&1 | tail -1 | sed "s/^/$(date +%T) after: /"
say "checks-256k all done"
