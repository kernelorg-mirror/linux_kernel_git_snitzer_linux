#!/bin/bash
# ab266.sh: FLAMEGRAPH round 266 (Mike, 9 December: "see what happens
# when you enable them like was used for the artifact's \"pages reused
# early\"").  Round 205's ab-volatile.sh on build 565 (its own sunrpc
# 1C5F, which carries 620438ef6e15 and the move at the fill): round
# 186's framed READ pass (frame.sh) in turns: A, N as settled (t2-r2251,
# r2253); B, svc_reply_tx_volatile Y (t2-r2252, r2254), min age 0 and
# discard N throughout.  Then at Y the WRITE pass (t2-r2255) and an IOPS
# run (t2-r2256), and an IOPS run at N beside it (t2-r2257).  The
# parameter is read as a connection is accepted: it is set through
# step.sh before each run's mount, with EXP_REPLY_TX_VOLATILE exported
# so that settled.sh apply inside the run holds it, and N again after
# each Y run and on any exit.
set -u
X=/home/serviceadmin/snitm/kernel/linux/NFSD_TCP_WRITE_ZEROCOPY/xeu-rig; cd "$X" || exit 1
. ./common.sh > /dev/null 2>&1
P=/sys/module/sunrpc/parameters
R0=${R0:-2251}; SRCV=${SRCV:-1C5FB3C91D182CDB1D122B9}
R=(); for i in 0 1 2 3 4 5 6; do R[$i]=$((R0 + i)); done
LD=$L/ab266-$R0; mkdir -p $LD
say() { echo "$(date +%T) $*"; }
for n in ${R[@]}; do [ -e $L/t2-r$n ] && { say "t2-r$n exists"; exit 1; }; done
[ "$(cat /sys/kernel/kexec_crash_loaded)" = 1 ] || { say "kdump not armed"; exit 1; }
[ "$(ss -Htn state established '( sport = :2049 )' | wc -l)" = 0 ] || { say "a client is connected"; exit 1; }
[ "$(cat /sys/module/sunrpc/srcversion)" = $SRCV ] || { say "sunrpc is not $SRCV"; exit 1; }
[ "$(cat $P/svc_reply_tx_volatile)" = N ] || { say "svc_reply_tx_volatile is not N"; exit 1; }
[ "$(cat $P/svc_reply_tx_min_age_us)" = 0 ] || { say "svc_reply_tx_min_age_us is not 0"; exit 1; }
[ "$(cat $P/svc_reply_tx_discard)" = N ] || { say "svc_reply_tx_discard is not N"; exit 1; }
./settled.sh audit rest 2>&1 | tail -1 | grep -q 'the settled setting' || { say "not settled"; exit 1; }
trap 'echo N > $P/svc_reply_tx_volatile; unset EXP_REPLY_TX_VOLATILE; ./settled.sh apply > /dev/null 2>&1; say "on exit: svc_reply_tx_volatile $(cat $P/svc_reply_tx_volatile), $(./settled.sh audit rest 2>&1 | tail -1)"' EXIT
ns() { nstat -az "$1" | awk -v k="$1" '$1 == k {print $2}'; }
setv() {	# N or Y, before the run's mount
	./step.sh $LD vol-$1-$2 sh -c "echo $2 > $P/svc_reply_tx_volatile" || exit 1
	export EXP_REPLY_TX_VOLATILE=$2
	[ "$(cat $P/svc_reply_tx_volatile)" = $2 ] || { say "svc_reply_tx_volatile not $2"; exit 1; }
}
before() { l0=$(ns TcpExtTCPTxVolatileLost); t0=$(ns TcpRetransSegs); p0=$(ns TcpPassiveOpens); v0=$(cat $P/svc_reply_tx_volatile_stats); }
after() {	# n mode
	say "t2-r$1 $2: TCPTxVolatileLost +$(( $(ns TcpExtTCPTxVolatileLost) - l0 )), retransmits +$(( $(ns TcpRetransSegs) - t0 )), connections accepted +$(( $(ns TcpPassiveOpens) - p0 )) | stats before: $v0 | after: $(cat $P/svc_reply_tx_volatile_stats)"
	cat $P/svc_reply_tx_volatile_stats > $L/t2-r$1/volatile-stats.txt
	nstat -az > $L/t2-r$1/nstat-end.txt
}
mode() { [ $1 = B ] && echo Y || echo N; }

for r in ${R[0]}:A ${R[1]}:B ${R[2]}:A ${R[3]}:B; do
	IFS=: read -r n s <<< "$r"
	O=$L/t2-r$n
	[ "$(ss -Htn state established '( sport = :2049 )' | wc -l)" = 0 ] || { say "a client is connected"; exit 1; }
	setv $n $(mode $s)
	say "t2-r$n $s (svc_reply_tx_volatile $(mode $s)): READ pass"
	(
		for i in $(seq 3000); do [ -f $O/run/wire-sec.tsv ] && [ $(wc -l < $O/run/wire-sec.tsv) -ge 20 ] && break; sleep 0.2; done
		$SSHC "perf stat -a -x, -e uncore_imc/cas_count_read/,uncore_imc/cas_count_write/ -- sleep 5 2>&1" > $O/cli-mem.txt
	) &
	before
	../FLAMEGRAPH/186-read-pass-profile/frame.sh $n > $L/ab266-$n.out 2>&1
	wait
	say "t2-r$n $s: $(grep 'check:' $L/ab266-$n.out | sed 's/.*check: //')"
	say "t2-r$n $s: $(grep ' DMA ' $L/ab266-$n.out | sed 's/^t2-r[0-9]*: //')"
	say "t2-r$n $s: client memory $(awk -F, '/cas_count_read/ {r = $1} /cas_count_write/ {w = $1} END {printf "reads %.1f, writes %.1f GB/s", r * 1.048576 / 5 / 1000, w * 1.048576 / 5 / 1000}' $O/cli-mem.txt) | $(grep -E '^server CPUs busy' $O/run/summary.txt)"
	after $n $s
	setv $n N
done

n=${R[4]}; O=$L/t2-r$n
setv $n Y
say "t2-r$n B (Y): WRITE pass"
before
./write-check.sh $n > $L/ab266-$n.out 2>&1
say "t2-r$n B: $(grep -E 'PASS|FAIL|RERUN' $L/ab266-$n.out | tail -1)"
after $n B
setv $n N

for r in ${R[5]}:B ${R[6]}:A; do
	IFS=: read -r n s <<< "$r"
	O=$L/t2-r$n
	[ "$(ss -Htn state established '( sport = :2049 )' | wc -l)" = 0 ] || { say "a client is connected"; exit 1; }
	setv $n $(mode $s)
	say "t2-r$n $s (svc_reply_tx_volatile $(mode $s)): IOPS"
	before
	./settled-iops.sh run ../FLAMEGRAPH/108-4k-randread/nfs4k.sh $n:96 > $O.iops.out 2>&1
	say "t2-r$n $s: $(grep -h 'M IOPS' $O.iops.out | tail -1 | sed 's/ | files.*//; s/^.*: exit/exit/')"
	mkdir -p $O; after $n $s
	setv $n N
done
n=$(dmesg | sed -n "/zc-step vol-${R[0]}-N: start/,\$p" | grep -cE 'WARNING:|BUG:|Oops')
say "kernel warnings since the first run: $n"
say "ab266 all done"
