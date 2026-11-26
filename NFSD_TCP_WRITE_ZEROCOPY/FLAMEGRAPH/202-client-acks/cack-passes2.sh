#!/bin/bash
# cack-passes2.sh: FLAMEGRAPH round 202, steps 2 and 3 again, with
# cack.bt counting ACKs at __tcp_transmit_skb (t2-r1752 and r1753 ran
# the first cack.bt, whose __tcp_send_ack probe never fired).  From (Mike, 26 November:
# "yes, install bpftrace on the client and trace the ACKs, then try 2").
# READ passes (read-check.sh) with the client's RX rings at the settled
# 256 (t2-r1752) and at 512 (EXP_CLI_RX_RING=512, t2-r1753).  From each
# load's 20th second, 8 s of cack.bt on the client (why each of its ACKs
# goes, with its READs counted in the same window) and of ack-srv.bt on
# the server (the ACKs it takes and what they acknowledge).  The rings go
# back to 256 at the end, or on any exit.
set -u
X=/home/serviceadmin/snitm/kernel/linux/NFSD_TCP_WRITE_ZEROCOPY/xeu-rig; cd "$X" || exit 1
. ./common.sh > /dev/null 2>&1
H=$(cd ../FLAMEGRAPH/202-client-acks && pwd)
say() { echo "$(date +%T) $*"; }
for n in 1752 1753; do [ -e $L/t2-r$n ] && { say "t2-r$n exists"; exit 1; }; done
[ "$(cat /sys/kernel/kexec_crash_loaded)" = 1 ] || { say "kdump not armed"; exit 1; }
[ "$(ss -Htn state established '( sport = :2049 )' | wc -l)" = 0 ] || { say "a client is connected"; exit 1; }
[ "$(cat /sys/module/sunrpc/srcversion)" = EF5C4F276ACB7ADF5A4CCA3 ] || { say "sunrpc is not EF5C"; exit 1; }
./settled.sh audit rest 2>&1 | tail -1 | grep -q 'the settled setting' || { say "not settled"; exit 1; }
scp -q -o BatchMode=yes -i $KEY $H/cack.bt root@$CLIMGMT:/root/zc-cack2.bt || { say "no copy to the client"; exit 1; }
rings() {
	$SSHC "for d in ens3np0 ens6np0; do [ \$(ethtool -g \$d | awk '/^RX:/ {v = \$2} END {print v}') = $1 ] || ethtool -G \$d rx $1; done; sleep 3; for d in ens3np0 ens6np0; do ethtool -g \$d | awk -v d=\$d '/^RX:/ {v = \$2} END {printf \"%s rx %s \", d, v}'; done"
	for ip in ${CLIP[a]} ${CLIP[b]}; do ping -c 3 -W 2 $ip > /dev/null || { echo "no answer from $ip"; return 1; }; done
}
trap 'say "back to 256: $(rings 256)"; sleep 2; say "on exit: $(./settled.sh audit rest 2>&1 | tail -1)"' EXIT
for r in 1752:256 1753:512; do
	IFS=: read -r n e <<< "$r"
	O=$L/t2-r$n
	out=$(rings $e) || { say "t2-r$n: $out"; exit 1; }
	say "t2-r$n: $out"
	(
		for i in $(seq 3000); do [ -f $O/run/wire-sec.tsv ] && [ $(wc -l < $O/run/wire-sec.tsv) -ge 20 ] && break; sleep 0.2; done
		bpftrace -e "$(cat $H/ack-srv.bt) interval:s:8 { exit(); }" > $O/ack-srv.txt 2>&1 &
		$SSHC 'bpftrace -e "$(cat /root/zc-cack2.bt) interval:s:8 { exit(); }" 2>&1' > $O/cack.txt
		wait
	) &
	if [ $e = 256 ]; then ./read-check.sh $n | grep 'check:'; else EXP_CLI_RX_RING=$e ./read-check.sh $n | grep 'check:'; fi
	wait
	gb=$(grep -m1 '^total' $O/run.log | grep -oE '[0-9.]+' | head -1)
	R=$(awk -v g=$gb 'BEGIN {printf "%d", g * 8e9 / 262144}')
	say "t2-r$n: READs in the 8 s at $gb GB/s $R"
	awk -v R=$R '/^@acks\[/ {k = $0; sub(/^@acks\[/, "", k); sub(/\]: [0-9]+$/, "", k); printf "  client ACKs, %s: %.2f a READ\n", k, $NF / R} /^@acks_nothing_new\[/ {k = $0; sub(/^@acks_nothing_new\[/, "", k); sub(/\]: [0-9]+$/, "", k); printf "  of them acknowledging nothing new, %s: %.2f a READ\n", k, $NF / R} /^@calls:/ {printf "  __tcp_cleanup_rbuf calls %.2f a READ\n", $2 / R} /^@(clamp|rcv_wnd|mss):/ {print "  " $0}' $O/cack.txt
	awk -v R=$R '/^@(acks|acked_none):/ {printf "  server %s %.2f a READ\n", $1, $2 / R}' $O/ack-srv.txt
done
say "cack-passes2 all done"
