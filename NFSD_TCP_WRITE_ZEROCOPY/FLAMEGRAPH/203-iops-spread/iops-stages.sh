#!/bin/bash
# iops-stages.sh <n> [<n> ...]: FLAMEGRAPH round 203, step 2 (Mike, 27
# November: "yes, run several with the arrival and client queue
# stages").  iops-time.sh's run, once a run number, with two more
# stages, both taken untraced in the load's seconds 5 to 16 (the load is
# WARM=5 RUNTIME=20):
# - the call's arrival to its processing on the server: each server
#   socket's Recv-Q (calls received, not yet read by a receive pass) and
#   Send-Q (replies queued or unacknowledged), ss each second, summed by
#   server address;
# - the client's own queue: /proc/self/mountstats on the client at the
#   window's ends, each mount's READ queue (task start to transmit), rtt
#   (transmit to reply) and execute (the task's whole life), and the
#   client sockets' Recv-Q and Send-Q each second, by server address.
# A socket's bytes waiting become READs waiting by the mount's bytes a
# call and a reply (mountstats), and a wait by the mount's READ rate
# (Little's law).  The trace (port-time.bt, seconds 19 to 24) and iostat
# are as in iops-time.sh.
set -u
X=/home/serviceadmin/snitm/kernel/linux/NFSD_TCP_WRITE_ZEROCOPY/xeu-rig; cd "$X" || exit 1
. ./common.sh > /dev/null 2>&1
H=$(cd ../FLAMEGRAPH/203-iops-spread && pwd)
say() { echo "$(date +%T) $*"; }
[ $# -ge 1 ] || { say "iops-stages.sh <n> ..."; exit 1; }
for n in "$@"; do [ -e $L/t2-r$n ] && { say "t2-r$n exists"; exit 1; }; done
[ "$(cat /sys/kernel/kexec_crash_loaded)" = 1 ] || { say "kdump not armed"; exit 1; }
[ "$(cat /sys/module/sunrpc/srcversion)" = EF5C4F276ACB7ADF5A4CCA3 ] || { say "sunrpc is not EF5C"; exit 1; }
CLI='m() { awk -v t=$1 '\''/^device / {split($2, a, ":"); s = a[1]} $1 == "READ:" && s != "" {print t, s, $2, $5, $6, $7, $8, $9; s = ""}'\'' /proc/self/mountstats; }
m A; for i in 1 2 3 4 5 6 7 8 9 10; do ss -Htn state established "( dport = :2049 )" | awk '\''{split($4, p, ":"); print "S", p[1], $1, $2}'\''; sleep 1; done; m B'
for n in "$@"; do
	O=$L/t2-r$n
	[ "$(ss -Htn state established '( sport = :2049 )' | wc -l)" = 0 ] || { say "a client is connected"; exit 1; }
	./settled.sh audit rest 2>&1 | tail -1 | grep -q 'the settled setting' || { say "not settled"; exit 1; }
	say "t2-r$n: start"
	(
		W=$O/run/wire-sec.tsv
		for i in $(seq 3000); do [ -f $W ] && [ $(wc -l < $W) -ge 3 ] && break; sleep 0.2; done
		iostat -x -y 1 22 nvme0n1 nvme1n1 nvme2n1 nvme3n1 nvme4n1 nvme5n1 nvme6n1 nvme7n1 > $O/iostat.txt 2>&1 &
		for i in $(seq 3000); do [ $(wc -l < $W) -ge 6 ] && break; sleep 0.2; done
		$SSHC "$CLI" > $O/cli-stages.txt 2>&1 &
		for i in 1 2 3 4 5 6 7 8 9 10; do ss -Htn state established '( sport = :2049 )' | awk '{split($3, p, ":"); print p[1], $1, $2}'; sleep 1; done > $O/srv-ss.txt
		for i in $(seq 3000); do [ $(wc -l < $W) -ge 19 ] && break; sleep 0.2; done
		bpftrace -e "$(cat $H/port-time.bt) interval:s:5 { exit(); }" > $O/port-time.txt 2>&1
		wait
	) &
	./settled-iops.sh run ../FLAMEGRAPH/108-4k-randread/nfs4k.sh $n:96 > $O.iops.out 2>&1
	wait
	grep -E '^ *read: .*k IOPS' $O/run.log | sed "s/^/$(date +%T) t2-r$n /"
	say "t2-r$n: $(tail -1 $O.iops.out)"
	awk 'NR > 1 {printf "%.2f ", $3 + $4}' $O/run/wire-sec.tsv | sed "s/^/$(date +%T) t2-r$n wire a second (calls in, GB\/s): /"; echo
	awk '/^Device/ {s++; for (i = 1; i <= NF; i++) h[i] = $i; next}
		$1 ~ /^nvme[0-7]n1$/ && s <= 16 {d = $1; for (i = 1; i <= NF; i++) {if (h[i] == "aqu-sz") q[d] += $i; if (h[i] == "r/s") r[d] += $i}; c[d]++}
		END {for (j = 0; j < 8; j++) {d = "nvme" j "n1"; printf "%s %.0fk %.0fus  ", d, r[d] / c[d] / 1000, q[d] / r[d] * 1e6}; print ""}' $O/iostat.txt | sed "s/^/$(date +%T) t2-r$n drives untraced (r\/s, time a read): /"
	# Per server address: the client's stages (mountstats, untraced),
	# the sockets' waits (ss, untraced), the server's stages (traced).
	awk -v pt=$O/port-time.txt '
		FILENAME ~ /cli-stages/ && ($1 == "A" || $1 == "B") {k = $1; a = $2; ops[k, a] = $3; bs[k, a] = $4; br[k, a] = $5; qu[k, a] = $6; rt[k, a] = $7; ex[k, a] = $8; ad[a] = 1; next}
		FILENAME ~ /cli-stages/ && $1 == "S" {crq[$2] += $3; csq[$2] += $4; next}
		FILENAME ~ /srv-ss/ {srq[$1] += $2; ssq[$1] += $3; next}
		END {
			while ((getline l < pt) > 0) {split(l, f, " "); if (f[1] ~ /^@(n|decode_ns|io_ns|reply_ns)\[/) {k = f[1]; sub(/\[.*/, "", k); a = f[1]; sub(/^[^[]*\[/, "", a); sub(/\]:$/, "", a); v[a, k] = f[2]}}
			for (a in ad) {
				d = ops["B", a] - ops["A", a]; if (d <= 0) continue
				rate = d / 10.0; cb = (bs["B", a] - bs["A", a]) / d; rb = (br["B", a] - br["A", a]) / d
				printf "%s: %.0f k READs/s | client: queue %.0f us, rtt %.0f us, execute %.0f us | sockets (READs waiting, us): server in %.0f (%.0f), server out %.0f (%.0f), client in %.0f (%.0f), client out %.0f (%.0f) | server traced: decode %.1f, io %.1f, reply %.1f us\n", a, rate / 1000,
					(qu["B", a] - qu["A", a]) * 1000 / d, (rt["B", a] - rt["A", a]) * 1000 / d, (ex["B", a] - ex["A", a]) * 1000 / d,
					srq[a] / 10 / cb, srq[a] / 10 / cb / rate * 1e6, ssq[a] / 10 / rb, ssq[a] / 10 / rb / rate * 1e6,
					crq[a] / 10 / rb, crq[a] / 10 / rb / rate * 1e6, csq[a] / 10 / cb, csq[a] / 10 / cb / rate * 1e6,
					v[a, "@decode_ns"] / 1000, v[a, "@io_ns"] / 1000, v[a, "@reply_ns"] / 1000
			}
		}' $O/cli-stages.txt $O/srv-ss.txt | sort | sed "s/^/$(date +%T) t2-r$n /"
	say "t2-r$n on exit: $(./settled.sh audit rest 2>&1 | tail -1)"
done
say "iops-stages all done"
