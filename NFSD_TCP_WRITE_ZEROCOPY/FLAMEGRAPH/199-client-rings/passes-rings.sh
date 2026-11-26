#!/bin/bash
# passes-rings.sh: FLAMEGRAPH round 199, step 4 (Mike, 26 November: "run
# a WRITE check and IOPS at rx 256 and 512").  With the client's RX rings
# at 256 entries, a write-check.sh pass (t2-r1718) and two settled-iops
# runs of nfs4k.sh at iodepth 96 (t2-r1719, r1720); then at 512 the same
# (t2-r1721; t2-r1722, r1723).  Two IOPS runs a size, since a run after
# its files were written reads low (round 199's t2-r1707).  Each with the
# client ports' drops and the server's retransmissions; the rings go back
# to 1024 at the end, or on any exit.
set -u
X=/home/serviceadmin/snitm/kernel/linux/NFSD_TCP_WRITE_ZEROCOPY/xeu-rig; cd "$X" || exit 1
. ./common.sh > /dev/null 2>&1
say() { echo "$(date +%T) $*"; }
for n in 1718 1719 1720 1721 1722 1723; do [ -e $L/t2-r$n ] && { say "t2-r$n exists"; exit 1; }; done
[ "$(cat /sys/kernel/kexec_crash_loaded)" = 1 ] || { say "kdump not armed"; exit 1; }
[ "$(ss -Htn state established '( sport = :2049 )' | wc -l)" = 0 ] || { say "a client is connected"; exit 1; }
[ "$(cat /sys/module/sunrpc/srcversion)" = EF5C4F276ACB7ADF5A4CCA3 ] || { say "sunrpc is not EF5C"; exit 1; }
./settled.sh audit rest 2>&1 | tail -1 | grep -q 'the settled setting' || { say "not settled"; exit 1; }
rings() {
	$SSHC "for d in ens3np0 ens6np0; do [ \$(ethtool -g \$d | awk '/^RX:/ {v = \$2} END {print v}') = $1 ] || ethtool -G \$d rx $1; done; sleep 3; for d in ens3np0 ens6np0; do ethtool -g \$d | awk -v d=\$d '/^RX:/ {v = \$2} END {printf \"%s rx %s \", d, v}'; done"
	for ip in ${CLIP[a]} ${CLIP[b]}; do ping -c 3 -W 2 $ip > /dev/null || { echo "no answer from $ip"; return 1; }; done
}
trap 'say "back to 1024: $(rings 1024)"' EXIT
cdrops() { $SSHC "for d in ens3np0 ens6np0; do ethtool -S \$d | awk '/ rx_out_of_buffer:| rx_discards_phy:/ {s += \$2} END {print s + 0}'; done" | awk '{s += $1} END {print s}'; }
retrans() { nstat -az TcpRetransSegs | awk '$1 == "TcpRetransSegs" {print $2}'; }
for r in 256:1718:w 256:1719:i 256:1720:i 512:1721:w 512:1722:i 512:1723:i; do
	IFS=: read -r e n k <<< "$r"
	out=$(rings $e) || { say "t2-r$n: $out"; exit 1; }
	d0=$(cdrops); t0=$(retrans)
	if [ $k = w ]; then
		v=$(./write-check.sh $n | grep 'check:' | sed 's/^[0-9:]* //')
	else
		v=$(./settled-iops.sh run ../FLAMEGRAPH/108-4k-randread/nfs4k.sh $n:96 2>&1 | grep 'M IOPS' | sed 's/^[0-9:]* //')
		./settled.sh audit rest 2>&1 | tail -1 | grep -q 'the settled setting' || { say "t2-r$n: not settled after"; exit 1; }
	fi
	d1=$(cdrops); t1=$(retrans)
	say "rx $e | $v | client drops $((d1 - d0)) | server retransmits $((t1 - t0))"
done
say "after: $(./settled.sh audit rest 2>&1 | tail -1)"
say "passes-rings all done"
