#!/bin/bash
# trips264.sh <n>: FLAMEGRAPH round 264, step 1, an IOPS run
# (settled-iops.sh, nfs4k.sh <n>:96) with trips264.bt on the client for
# 8 s from the load's eighth second, the client's NFSv3 READ calls
# counted over the same 8 s: the work items a READ queues on rpciod,
# xprtiod, nfsiod and the rest, and its context switches.  The probes
# cost the client CPU: the run's IOPS are not to be compared.
set -u
n=${1:?batch263.sh <run number>}
X=/home/serviceadmin/snitm/kernel/linux/NFSD_TCP_WRITE_ZEROCOPY/xeu-rig; cd "$X" || exit 1
. ./common.sh > /dev/null 2>&1
R=$X/../FLAMEGRAPH/264-client-trips O=$L/t2-r$n
say() { echo "$(date +%T) $*"; }
[ -e $O ] && { say "t2-r$n exists"; exit 1; }
$SSHC "cat > /tmp/trips264.bt" < $R/trips264.bt
(
	W=$O/run/wire-sec.tsv
	for i in $(seq 3000); do [ -f $W ] && [ $(wc -l < $W) -ge 8 ] && break; sleep 0.2; done
	$SSHC "r() { awk '/^proc3 /{print \$9}' /proc/net/rpc/nfs; }; r0=\$(r); bpftrace -q /tmp/trips264.bt; r1=\$(r); echo; echo \"@client_read_calls: \$((r1 - r0))\"" > $O.bt 2>&1
) & sp=$!
./settled-iops.sh run ../FLAMEGRAPH/108-4k-randread/nfs4k.sh $n:96 > $O.log 2>&1
wait $sp
mv $O.bt $O/trips264.txt
say "$(grep -E "t2-r$n 4k randread" $O.log | tail -1 | sed 's/^[0-9:]* //')"
cat $O/trips264.txt
