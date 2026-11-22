#!/bin/bash
# iops-conn.sh: FLAMEGRAPH round 177, plain IOPS runs with the drain
# passes counted per connection (Mike, 22 November: "split the counts
# per connection and run 3").  As iops-drain.sh, with the sunrpc built
# from the tip, bf7f6b82e238d "SUNRPC: Count the rtc drain passes per
# connection", into $L/sunrpc-177-conn: the build (refused if an
# export's version differs, so updates/'s nfsd FDC9... loads as it is),
# the swap, settled.sh apply, then round 174's iops.sh for t2-r1412 to
# r1414, each with rtc_stats (its "conn" lines included) copied at the
# load's eighth second and 4 s and 8 s later.  No passes: the change
# only counts.  The new sunrpc is left in updates/.
set -u
X=/home/serviceadmin/snitm/kernel/linux/NFSD_TCP_WRITE_ZEROCOPY/xeu-rig; cd "$X" || exit 1
. ./common.sh > /dev/null 2>&1
B=$L/sunrpc-177-conn; LD=/var/tmp/zc-run-logs/iops-conn-177; mkdir -p $LD
U=/lib/modules/$(uname -r)/updates; NSV=FDC929E3275B75DD934AAAC
RS=/sys/kernel/debug/nfsd/rtc_stats
st() { ./step.sh $LD "$@"; }
say() { echo "$(date +%T) $*"; }
for n in $(seq 1412 1414); do [ -e $L/t2-r$n ] && { say "t2-r$n exists"; exit 1; }; done
[ "$(git -C ../.. log -1 --format=%h --abbrev=13 -- net/sunrpc)" = bf7f6b82e238d ] || { say "net/sunrpc's last commit is not bf7f6b82e238d"; exit 1; }
[ -z "$(git -C ../.. status --porcelain -- net/sunrpc include/linux/sunrpc)" ] || { say "uncommitted changes in sunrpc"; exit 1; }
[ "$(cat /sys/kernel/kexec_crash_loaded)" = 1 ] || { say "kdump not armed"; exit 1; }
[ "$(ss -Htn state established '( sport = :2049 )' | wc -l)" = 0 ] || { say "a client is connected"; exit 1; }
[ "$(modinfo -F srcversion $U/nfsd.ko)" = $NSV ] || { say "updates/'s nfsd is not $NSV"; exit 1; }
st build ./build-sunrpc.sh $B || { say "build failed"; exit 1; }
grep -q "with another version in the new one: 0; missing from it: 0" $LD/build.out || { say "exports differ: $(tail -1 $LD/build.out)"; exit 1; }
SV=$(modinfo -F srcversion $B/sunrpc/sunrpc.ko); say "built sunrpc $SV"
rm -rf $LD/stack; mkdir -p $LD/stack; cp $B/sunrpc/sunrpc.ko $U/nfsd.ko $LD/stack/; sync
st install env STACK=$LD/stack SUNRPC_KO=none ./swap-sunrpc.sh
st settled ./settled.sh apply
[ "$(cat /sys/module/sunrpc/srcversion)" = $SV ] && [ "$(cat /sys/module/nfsd/srcversion)" = $NSV ] ||
	{ say "running sunrpc $(cat /sys/module/sunrpc/srcversion), nfsd $(cat /sys/module/nfsd/srcversion)"; exit 1; }
grep -q '^drain_4_6 ' $RS && grep -qa 'conn %pISpc' $B/sunrpc/sunrpc.ko || { say "the sunrpc has no per-connection counts"; exit 1; }
say "installed: sunrpc $SV, nfsd $NSV; at rest: $(grep '^pool_' $RS | paste -sd' '); $(./settled.sh audit rest 2>&1 | tail -1)"
sampler() {	# sampler <n>: rtc_stats at the load's eighth second, then 4 s and 8 s on
	local O=$L/t2-r$1 W=$L/t2-r$1/run/wire-sec.tsv i
	for i in $(seq 3000); do [ -f $W ] && [ $(wc -l < $W) -ge 8 ] && break; sleep 0.2; done
	[ -f $W ] || return
	mkdir -p $O/conn
	cat $RS > $O/conn/rtc-t0.txt; sleep 4; cat $RS > $O/conn/rtc-t4.txt; sleep 4; cat $RS > $O/conn/rtc-t8.txt
}
for n in 1412 1413 1414; do
	sampler $n & sp=$!
	../FLAMEGRAPH/174-kernel-ee747d2/iops.sh $n
	wait $sp
	O=$L/t2-r$n/conn
	for t in t0 t4 t8; do
		[ -f $O/rtc-$t.txt ] || continue
		echo "  $t: $(grep -E '^(pool_rqsts|send_batches|sends|drain_)' $O/rtc-$t.txt | paste -sd' ')"
		echo "      connections: $(grep -c "^conn " $O/rtc-$t.txt)"
		awk '$1 == "placed" { for (i = 2; i <= NF; i++) { split($i, a, ":"); c++; k[a[2]]++ } } END { printf "      placed: %d CPUs;", c; for (x in k) printf " %d with %s", k[x], x; print "" }' $O/rtc-$t.txt
	done
done
say "after: sunrpc $(cat /sys/module/sunrpc/srcversion), nfsd $(cat /sys/module/nfsd/srcversion); $(./settled.sh audit rest 2>&1 | tail -1)"
say "iops-conn all done"
