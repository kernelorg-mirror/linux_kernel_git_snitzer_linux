#!/bin/bash
# batch263.sh <n>: FLAMEGRAPH round 263, an IOPS run (settled-iops.sh,
# nfs4k.sh <n>:96) with batch263.bt on the client for 8 s from the
# load's eighth second, the client's NFSv3 READ calls counted over the
# same 8 s (Mike, 3 December: "just run H259 again but inspect to see if
# it uses batching on the client at all?").  The probes cost the client
# CPU: the run's IOPS are not to be compared.
set -u
n=${1:?batch263.sh <run number>}
X=/home/serviceadmin/snitm/kernel/linux/NFSD_TCP_WRITE_ZEROCOPY/xeu-rig; cd "$X" || exit 1
. ./common.sh > /dev/null 2>&1
R=$X/../FLAMEGRAPH/263-iops-profile O=$L/t2-r$n
say() { echo "$(date +%T) $*"; }
[ -e $O ] && { say "t2-r$n exists"; exit 1; }
$SSHC "cat > /tmp/batch263.bt" < $R/batch263.bt
(
	W=$O/run/wire-sec.tsv
	for i in $(seq 3000); do [ -f $W ] && [ $(wc -l < $W) -ge 8 ] && break; sleep 0.2; done
	$SSHC "r() { awk '/^proc3 /{print \$9}' /proc/net/rpc/nfs; }; r0=\$(r); bpftrace -q /tmp/batch263.bt; r1=\$(r); echo; echo \"@client_read_calls: \$((r1 - r0))\"" > $O.bt 2>&1
) & sp=$!
./settled-iops.sh run ../FLAMEGRAPH/108-4k-randread/nfs4k.sh $n:96 > $O.log 2>&1
wait $sp
mv $O.bt $O/batch263.txt
say "$(grep -E "t2-r$n 4k randread" $O.log | tail -1 | sed 's/^[0-9:]* //')"
cat $O/batch263.txt
