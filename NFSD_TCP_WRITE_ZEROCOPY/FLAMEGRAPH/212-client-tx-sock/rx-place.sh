#!/bin/bash
# rx-place.sh <n>: FLAMEGRAPH round 212, candidate 2 (Mike, 29 November:
# "yes, do 2 first then 1").  One settled-iops.sh run of nfs4k.sh
# <n>:96, and from the load's eighth second rx-place.bt for 4 s on the
# client: for each sunrpc socket, the CPUs its packets arrive on and
# the CPUs its receiving kworker reads it on, and how often a read is on
# the CPU of that socket's last arrival.  The probes cost the run some
# of its rate; the run's IOPS are not a result.  Into $L/t2-r<n>/:
# rx-place.txt (bpftrace's maps) and rx-place-sum.txt.
cd /home/serviceadmin/snitm/kernel/linux/NFSD_TCP_WRITE_ZEROCOPY/xeu-rig || exit 1
. ./common.sh
n=${1:?rx-place.sh <n>}; O=$L/t2-r$n; P=../FLAMEGRAPH/212-client-tx-sock
[ -e $O ] && { echo "t2-r$n exists"; exit 1; }
mkdir -p $O
(
	W=$O/run/wire-sec.tsv
	for i in $(seq 1500); do [ -f $W ] && [ $(wc -l < $W) -ge 8 ] && break; sleep 0.2; done
	$SSHC "bpftrace -q -" < $P/rx-place.bt > $O/rx-place.txt 2>&1
) &
./settled-iops.sh run ../FLAMEGRAPH/108-4k-randread/nfs4k.sh $n:96; rc=$?
wait
awk -F'[][,: ]+' '
/^@same/ { same = $NF } /^@diff/ { diff = $NF }
/^@rx\[/ { k = $2; rx[k] += $NF; rxc[k, $3] += $NF; if (!((k, $3) in seenrx)) { seenrx[k, $3] = 1; nrx[k]++ } socks[k] = 1 }
/^@rd\[/ { k = $2; rd[k] += $NF; if (!((k, $3) in seenrd)) { seenrd[k, $3] = 1; nrd[k]++ } }
END {
	printf "reads on the CPU of the socket'"'"'s last arrival: %d of %d (%.1f%%)\n", same, same + diff, 100 * same / (same + diff)
	for (k in socks) { s++; if (nrx[k] == 1) one++; tr += nrx[k]; td += nrd[k]
		m = 0; for (c = 0; c < 48; c++) if (rxc[k, c] > m) m = rxc[k, c]; top += m / rx[k] }
	printf "sockets %d: arrival CPUs a socket %.1f on average (%d on one CPU only), the top CPU %.1f%% of a socket'"'"'s arrivals; reading CPUs a socket %.1f on average\n", s, tr / s, one, 100 * top / s, td / s
}' $O/rx-place.txt > $O/rx-place-sum.txt
cat $O/rx-place-sum.txt
exit $rc
