#!/bin/bash
# place215.sh N: FLAMEGRAPH round 215, t2-rN's placement: nfsd CPUs
# serving both ports (placed.txt), connections and the ring CPUs each
# nfsd CPU receives from (conn.txt, each connection's busiest CPUs).
d=/var/tmp/zc-run-logs/t2-r$1
awk '/^conn/ { split($2, a, ":"); split(a[1], ip, "."); p[$4][ip[3]] = 1 } END { m = 0; for (c in p) { k = 0; for (x in p[c]) k++; if (k > 1) m++ } printf "t2-r%s: nfsd CPUs with both ports %d of %d; ", N, m, length(p) }' N=$1 $d/placed.txt
# conn.bt: rx by client port, major CPU; tx by client port, major CPU
awk -F'[][, :]+' '/^@rx/ { if ($4 > rx[$2]) { rx[$2] = $4; rc[$2] = $3 } } /^@tx/ { if ($4 > tx[$2]) { tx[$2] = $4; tc[$2] = $3 } }
END { for (p in tc) { n[tc[p]]++; if (p in rc) { r[tc[p]][rc[p]] = 1; same = (int(rc[p] / 8) == int(tc[p] / 8)) ? same + 1 : same } }
	s = 0; for (c in r) { k = 0; for (x in r[c]) k++; s += k }
	printf "%d connections; ring CPUs an nfsd CPU receives from %.2f on average\n", length(tc), s / length(r) }' $d/conn.txt
