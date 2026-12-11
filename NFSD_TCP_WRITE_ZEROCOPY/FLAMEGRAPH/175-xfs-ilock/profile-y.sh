#!/bin/bash
# profile-y.sh [first] [count]: FLAMEGRAPH round 175, profile runs at
# xfs.read_skip_ili_ab Y to set a fast run's stages against a slow one's
# (Mike, 21 November: "we should do more profile runs with Y to catch
# whatever the difference is between slow and fast").  After ab-ili.sh,
# on the same boot and modules.  Each run is profile-net.sh <n> (one
# settled-iops.sh run of nfs4k.sh at iodepth 96, 8 s of perf record -a
# -g at 999 Hz from its eighth second) with the rtc send counters over
# the run and the connections' spread from run/ss-server.txt beside its
# rate.  Runs t2-r<first> on, <count> of them: 1362 and 6 when not
# given.  The switch is left at Y.  NFSD_SV= names the nfsd srcversion
# to run on (updates/'s 9D4F... when not given); each run also prints
# prepare_creds() and put_cred_rcu() a READ from its profile.  SUNRPC_SV=
# names the sunrpc srcversion (round 175's AAC8... when not given).
# XFS_SV= names the xfs srcversion (round 175's 9A7D... when not
# given); an xfs without the switch (the change kept, the switch
# dropped, as in build 550) runs as it is, and the switch reads none.
cd /home/serviceadmin/snitm/kernel/linux/NFSD_TCP_WRITE_ZEROCOPY/xeu-rig || exit 1
. ./common.sh > /dev/null 2>&1
F=${1:-1362}; C=${2:-6}
G=/var/tmp/zc-run-logs/546; mkdir -p $G
PRM=/sys/module/xfs/parameters/read_skip_ili_ab
RS=/sys/kernel/debug/nfsd/rtc_stats
say() { echo "$(date +%T) $*"; }
for n in $(seq $F $((F + C - 1))); do [ -e $L/t2-r$n ] && { say "t2-r$n exists"; exit 1; }; done
[ "$(cat /sys/kernel/kexec_crash_loaded)" = 1 ] || { say "kdump not armed"; exit 1; }
ili() { cat $PRM 2>/dev/null || echo none; }
XFS_SV=${XFS_SV:-9A7D8BF14466BCC1EC7D5E9}
[ "$(cat /sys/module/xfs/srcversion)" = $XFS_SV ] ||
	{ say "not the xfs.ko asked for ($XFS_SV): xfs $(cat /sys/module/xfs/srcversion)"; exit 1; }
SUNRPC_SV=${SUNRPC_SV:-AAC8D247BDF5AB573764F3A}
[ "$(cat /sys/module/sunrpc/srcversion)" = $SUNRPC_SV ] ||
	{ say "not the sunrpc.ko asked for ($SUNRPC_SV): sunrpc $(cat /sys/module/sunrpc/srcversion)"; exit 1; }
NFSD_SV=${NFSD_SV:-9D4F20021EC42BD62FA30DF}
[ "$(cat /sys/module/nfsd/srcversion)" = $NFSD_SV ] ||
	{ say "not round 175's nfsd.ko: nfsd $(cat /sys/module/nfsd/srcversion)"; exit 1; }
[ "$(ss -Htn state established '( sport = :2049 )' | wc -l)" = 0 ] || { say "NFS connections are up"; exit 1; }
[ -e $PRM ] && echo Y > $PRM
say "running: $(uname -r), xfs $(cat /sys/module/xfs/srcversion), sunrpc $(cat /sys/module/sunrpc/srcversion), nfsd $(cat /sys/module/nfsd/srcversion), read_skip_ili_ab $(ili)"
say "$(./settled.sh apply 2>&1 | tail -1)"
for n in $(seq $F $((F + C - 1))); do
	say "t2-r$n profile at read_skip_ili_ab $(ili)"
	cat $RS > /dev/shm/zc-rs.0
	../FLAMEGRAPH/165-server-net/profile-net.sh $n > $G/t2-r$n.prof.log 2>&1
	cat $RS > /dev/shm/zc-rs.1
	mkdir -p $L/t2-r$n/conn
	join /dev/shm/zc-rs.0 /dev/shm/zc-rs.1 | awk '{print $1, $3 - $2}' > $L/t2-r$n/conn/rtc_stats.delta
	line=$(grep -E "t2-r$n 4k" $G/t2-r$n.prof.log | tail -1)
	echo "$line" | cut -d' ' -f2- | sed 's/ | files[^|]*//'
	echo "$line" | awk -v n=$n '{ for (i = 1; i <= NF; i++) { if ($i == "IOPS") m = $(i - 2); if ($i == "busy") { k++; if (k == 1) s = $(i + 1); if (k == 2) c = $(i + 1) } } sub("%", "", s); sub("%", "", c); if (m) printf "t2-r%s: server %.2f us, client %.2f us of CPU a READ\n", n, s / 100 * 64 / m, c / 100 * 48 / m }'
	awk '{v[$1]=$2} END{if (v["send_batches"]) printf "  replies/pass %.2f budget_exhausted %d send_nospace %d\n", v["sends"]/v["send_batches"], v["budget_exhausted"], v["send_nospace"]}' $L/t2-r$n/conn/rtc_stats.delta
	awk '/^ESTAB/ { split($4, a, ":"); ip = a[1] }
	/bytes_sent:/ { for (i = 1; i <= NF; i++) if ($i ~ /^bytes_sent:/) { v = substr($i, 12) / 1e6; k = (ip ~ /192\.168\.1\./) ? "a" : "b"; if (!(k in mn) || v < mn[k]) mn[k] = v; if (v > mx[k]) mx[k] = v } }
	END { if (mn["a"] && mn["b"]) printf "  slowest conn %.0f / %.0f MB, max/min %.2f / %.2f\n", mn["a"], mn["b"], mx["a"]/mn["a"], mx["b"]/mn["b"] }' $L/t2-r$n/run/ss-server.txt
	cat $L/t2-r$n/stages.txt
	R=$(awk '{print $2}' $L/t2-r$n/prof-window.txt)
	awk -v R=$R '/;prepare_creds[; ]/ {p += $NF} /;put_cred_rcu[; ]/ {q += $NF} END {printf "  creds: prepare_creds %.3f us, put_cred_rcu %.3f us a READ\n", p / 999 / R * 1e6, q / 999 / R * 1e6}' $L/t2-r$n/nfsd.folded
done
say "after: read_skip_ili_ab $(ili); $(./settled.sh audit rest 2>&1 | tail -1)"
say "profile-y all done"
