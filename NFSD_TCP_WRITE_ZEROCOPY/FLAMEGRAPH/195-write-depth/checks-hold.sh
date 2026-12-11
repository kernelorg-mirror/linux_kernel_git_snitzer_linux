#!/bin/bash
# checks-hold.sh: FLAMEGRAPH round 195, step 11 (Mike, 25 November:
# "inclined to keep it, but do run 3 more WRITE checks").  Three
# write-check.sh passes in a row on H, the record-hold stack built from
# a9b19fecebeec (sunrpc 6526, nfsd 3B32), t2-r1686 to r1688, each with
# the budget's admissions, window pauses, records held and their wait,
# and the rings' tail drops.  H stays loaded after, for the profile.
set -u
X=/home/serviceadmin/snitm/kernel/linux/NFSD_TCP_WRITE_ZEROCOPY/xeu-rig; cd "$X" || exit 1
. ./common.sh > /dev/null 2>&1
LD=/var/tmp/zc-run-logs/checks-hold-195; mkdir -p $LD
NSV=3B322B07C681FF4DDC51542
H=/var/tmp/zc-run-logs/svcstack-195-hold/stack HSV=65261B76A4CB25B674026CA
st() { ./step.sh $LD "$@"; }
say() { echo "$(date +%T) $*"; }
for n in 1686 1687 1688; do [ -e $L/t2-r$n ] && { say "t2-r$n exists"; exit 1; }; done
[ "$(cat /sys/kernel/kexec_crash_loaded)" = 1 ] || { say "kdump not armed"; exit 1; }
[ "$(ss -Htn state established '( sport = :2049 )' | wc -l)" = 0 ] || { say "a client is connected"; exit 1; }
[ "$(modinfo -F srcversion $H/sunrpc.ko)" = $HSV ] || { say "H is not sunrpc $HSV"; exit 1; }
if [ "$(cat /sys/module/sunrpc/srcversion)" != $HSV ]; then
	st install-$HSV env STACK=$H SUNRPC_KO=none ./swap-sunrpc.sh
	st settled-$HSV ./settled.sh apply
fi
./settled.sh audit rest 2>&1 | tail -1 | grep -q 'the settled setting' || { say "not settled: $(./settled.sh audit rest 2>&1 | tail -1)"; exit 1; }
[ "$(cat /sys/module/sunrpc/srcversion)" = $HSV ] && [ "$(cat /sys/module/nfsd/srcversion)" = $NSV ] ||
	{ say "running sunrpc $(cat /sys/module/sunrpc/srcversion), nfsd $(cat /sys/module/nfsd/srcversion)"; exit 1; }
say "running sunrpc $HSV, nfsd $NSV; the settled setting"
S=/sys/module/sunrpc/parameters/svc_tcp_rx_budget_stats
for n in 1686 1687 1688; do
	a=$(cat $S)
	./write-check.sh $n > $LD/wc-$n.out 2>&1
	b=$(cat $S)
	d=$(printf '%s\n%s\n' "$a" "$b" | awk 'NR == 1 {for (i = 1; i < NF; i += 2) v[$i] = $(i + 1); next} {for (i = 1; i < NF; i += 2) if ($i == "admitted" || $i == "target_paused" || $i == "target_held" || $i == "target_held_us") printf "%s +%d ", $i, $(i + 1) - v[$i]}')
	say "t2-r$n: $(grep -E 'write check' $LD/wc-$n.out | sed 's/.*write check: //')"
	say "t2-r$n: $d"
	say "t2-r$n: $(grep -h '^rings of' $L/t2-r$n/run/summary.txt | grep -oE 'drops tail [0-9]+' | awk '{s += $3; if ($3 > m) m = $3} END {printf "tail drops %d, the most on a ring %d", s, m}')"
done
say "checks-hold all done"
