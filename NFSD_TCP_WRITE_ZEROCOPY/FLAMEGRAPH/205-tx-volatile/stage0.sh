#!/bin/bash
# stage0.sh <n> [<n> ...]: FLAMEGRAPH round 205, stage 0 (Mike, 27
# November: "I want to fully explore the TX idea": free a reply's pages
# the moment the NIC has sent them, re-read on a loss, reuse them LIFO).
# Before any code, how much it would take out: round 186's framed READ
# pass (frame.sh: read-check.sh, the memory and cache fills and ten ss
# samples from the load's 20th second), and txack.bt from its 28th
# second for 5 s, after frame.sh's window: on the server's NFS sockets,
# the bytes the NIC has finished with that TCP still holds for a
# retransmit, the time from a segment's transmit completion to its ACK,
# and every retransmit.  Nothing is changed on the host.
set -u
X=/home/serviceadmin/snitm/kernel/linux/NFSD_TCP_WRITE_ZEROCOPY/xeu-rig; cd "$X" || exit 1
. ./common.sh > /dev/null 2>&1
H=$(cd ../FLAMEGRAPH/205-tx-volatile && pwd)
say() { echo "$(date +%T) $*"; }
[ $# -ge 1 ] || { say "stage0.sh <n> ..."; exit 1; }
for n in "$@"; do [ -e $L/t2-r$n ] && { say "t2-r$n exists"; exit 1; }; done
[ "$(cat /sys/kernel/kexec_crash_loaded)" = 1 ] || { say "kdump not armed"; exit 1; }
[ "$(cat /sys/module/sunrpc/srcversion)" = EF5C4F276ACB7ADF5A4CCA3 ] || { say "sunrpc is not EF5C"; exit 1; }
for n in "$@"; do
	O=$L/t2-r$n
	[ "$(ss -Htn state established '( sport = :2049 )' | wc -l)" = 0 ] || { say "a client is connected"; exit 1; }
	./settled.sh audit rest 2>&1 | tail -1 | grep -q 'the settled setting' || { say "not settled"; exit 1; }
	say "t2-r$n: start"
	(
		W=$O/run/wire-sec.tsv
		for i in $(seq 6000); do [ -f $W ] && [ $(wc -l < $W) -ge 28 ] && break; sleep 0.2; done
		ss -Htn state established '( sport = :2049 )' | wc -l > $O/socks.txt
		bpftrace -e "$(cat $H/txack.bt) interval:s:5 { exit(); }" > $O/txack.txt 2>&1
	) &
	../FLAMEGRAPH/186-read-pass-profile/frame.sh $n > $O.frame.out 2>&1
	wait
	grep 'check:' $O.frame.out | sed "s/.*check: /$(date +%T) t2-r$n check: /"
	say "$(cat $O/frame.txt)"
	"$H/stage0-read.sh" $O | sed "s/^/$(date +%T) t2-r$n /"
	say "t2-r$n on exit: $(./settled.sh audit rest 2>&1 | tail -1)"
done
say "stage0 all done"
