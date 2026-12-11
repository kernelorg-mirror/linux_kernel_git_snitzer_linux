#!/bin/bash
# ack-client.sh: FLAMEGRAPH round 202, step 1 (Mike, 26 November: "start
# round 202 on the client's ACKs").  Two READ passes (read-check.sh) at
# the settled setting, the client's RX rings at 256 (settled, t2-r1748)
# and at 1024 (EXP_CLI_RX_RING=1024, t2-r1749), round 200 having found the
# client's TCP send half again as much a READ at 256.  From each load's
# 20th second, 8 s of:
# - on the server, ack-srv.bt: each ACK the server takes, pure or with a
#   call, and the bytes it acknowledges;
# - on the client, perf record -g on a probe at tcp_send_ack (added and
#   removed around the pass), each ACK charged to its caller, and nstat's
#   TcpOutSegs, TcpExtDelayedACKs and TcpExtTCPAckCompressed;
# - the client's NFS READs, for a count a READ.
# The rings go back to 256 at the end, or on any exit.
set -u
X=/home/serviceadmin/snitm/kernel/linux/NFSD_TCP_WRITE_ZEROCOPY/xeu-rig; cd "$X" || exit 1
. ./common.sh > /dev/null 2>&1
H=$(cd ../FLAMEGRAPH/202-client-acks && pwd)
say() { echo "$(date +%T) $*"; }
for n in 1748 1749; do [ -e $L/t2-r$n ] && { say "t2-r$n exists"; exit 1; }; done
[ "$(cat /sys/kernel/kexec_crash_loaded)" = 1 ] || { say "kdump not armed"; exit 1; }
[ "$(ss -Htn state established '( sport = :2049 )' | wc -l)" = 0 ] || { say "a client is connected"; exit 1; }
[ "$(cat /sys/module/sunrpc/srcversion)" = EF5C4F276ACB7ADF5A4CCA3 ] || { say "sunrpc is not EF5C"; exit 1; }
./settled.sh audit rest 2>&1 | tail -1 | grep -q 'the settled setting' || { say "not settled"; exit 1; }
rings() {
	$SSHC "for d in ens3np0 ens6np0; do [ \$(ethtool -g \$d | awk '/^RX:/ {v = \$2} END {print v}') = $1 ] || ethtool -G \$d rx $1; done; sleep 3; for d in ens3np0 ens6np0; do ethtool -g \$d | awk -v d=\$d '/^RX:/ {v = \$2} END {printf \"%s rx %s \", d, v}'; done"
	for ip in ${CLIP[a]} ${CLIP[b]}; do ping -c 3 -W 2 $ip > /dev/null || { echo "no answer from $ip"; return 1; }; done
}
trap 'say "back to 256: $(rings 256)"; $SSHC "perf probe -q -d probe:tcp_send_ack" 2> /dev/null; say "on exit: $(./settled.sh audit rest 2>&1 | tail -1)"' EXIT
for r in 1748:256 1749:1024; do
	IFS=: read -r n e <<< "$r"
	O=$L/t2-r$n
	out=$(rings $e) || { say "t2-r$n: $out"; exit 1; }
	say "t2-r$n: $out"
	$SSHC "perf probe -q -a tcp_send_ack" || { say "no probe on the client"; exit 1; }
	(
		for i in $(seq 3000); do [ -f $O/run/wire-sec.tsv ] && [ $(wc -l < $O/run/wire-sec.tsv) -ge 20 ] && break; sleep 0.2; done
		bpftrace -e "$(cat $H/ack-srv.bt) interval:s:8 { exit(); }" > $O/ack-srv.txt 2>&1 &
		$SSHC "r() { awk '/^proc3 /{print \$9}' /proc/net/rpc/nfs; }; n() { cat /proc/net/snmp /proc/net/netstat | awk '\$1 == \"Tcp:\" || \$1 == \"TcpExt:\" {if (h[\$1] == \"\") {h[\$1] = 1; for (i = 2; i <= NF; i++) k[\$1, i] = \$i} else for (i = 2; i <= NF; i++) if (k[\$1, i] ~ /^(OutSegs|DelayedACKs|TCPAckCompressed)\$/) printf \"%s %s \", k[\$1, i], \$i}'; }
			r0=\$(r); n0=\$(n); perf record -q -a -g -e probe:tcp_send_ack -o /dev/shm/zc-c202-$n.data -- sleep 8 > /dev/null 2>&1; r1=\$(r); n1=\$(n)
			echo reads \$((r1 - r0)); echo before \$n0; echo after \$n1
			perf script -i /dev/shm/zc-c202-$n.data -F ip,sym 2>/dev/null | awk '/^\$/ {if (c != \"\") k[c]++; c = \"\"; f = 0; next} {s = \$2} s ~ /tcp_send_ack/ {f = 1; next} f && c == \"\" {c = s} END {if (c != \"\") k[c]++; for (x in k) printf \"caller %d %s\\n\", k[x], x}' | sort -k2 -rn" > $O/ack-cli.txt 2>&1
		wait
	) &
	if [ $e = 256 ]; then ./read-check.sh $n | grep 'check:'; else EXP_CLI_RX_RING=$e ./read-check.sh $n | grep 'check:'; fi
	wait
	$SSHC "perf probe -q -d probe:tcp_send_ack"
	R=$(awk '/^reads/ {print $2}' $O/ack-cli.txt)
	say "t2-r$n: client READs in the 8 s $R"
	awk -v R=$R '/^before/ {for (i = 2; i < NF; i += 2) b[$i] = $(i + 1)} /^after/ {for (i = 2; i < NF; i += 2) printf "%s %.2f a READ  ", $i, ($(i + 1) - b[$i]) / R; print ""}' $O/ack-cli.txt
	awk -v R=$R '/^caller/ {t += $2; c[$3] = $2} END {printf "client tcp_send_ack %.2f a READ:", t / R; for (x in c) if (c[x] / t > 0.02) printf " %s %.0f%%", x, 100 * c[x] / t; print ""}' $O/ack-cli.txt
	awk -v R=$R '/^@(acks|pure|with_data|acked_none):/ {printf "server %s %.2f a READ  ", $1, $2 / R} /^@pure_acked:/ {printf "| pure ACK acknowledges %s B on average", $0} END {print ""}' $O/ack-srv.txt | sed 's/@pure_acked: { .count = [0-9]*, .average = \([0-9]*\), .total = [0-9]* }/\1/'
done
say "ack-client all done"
