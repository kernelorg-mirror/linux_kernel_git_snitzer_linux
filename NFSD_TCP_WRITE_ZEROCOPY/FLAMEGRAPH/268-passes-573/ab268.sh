#!/bin/bash
# ab268.sh: FLAMEGRAPH round 268, sixth part (Mike, 11 December: "yes,
# run the N/Y/N/Y framed READ A/B").  Round 266's ab266.sh on build 573
# (sunrpc 3D23), READ only: round 186's framed READ pass (frame.sh) in
# turns, svc_reply_tx_volatile N (t2-r2275, r2277) and Y (t2-r2276,
# r2278), min age 0 and discard N throughout.  Y is the settled setting
# since 10 December, so this round's rest is Y: the switch is set through
# step.sh before each run's mount (it is read as a connection is
# accepted), EXP_REPLY_TX_VOLATILE exported so that the run's own
# settled.sh apply holds it, and Y again after each run and on any exit.
# Logs in $L (/dev/shm/zc-run-logs), copied to the client's
# /var/tmp/tardis2-runlogs after each run.
set -u
X=/home/serviceadmin/snitm/kernel/linux/NFSD_TCP_WRITE_ZEROCOPY/xeu-rig; cd "$X" || exit 1
export L=${L:-/dev/shm/zc-run-logs}
. ./common.sh > /dev/null 2>&1
P=/sys/module/sunrpc/parameters
R0=${R0:-2275}; SRCV=${SRCV:-3D237F067BE4DDDC30C917B}
R=(); for i in 0 1 2 3; do R[$i]=$((R0 + i)); done
LD=$L/ab268-$R0; mkdir -p $LD
say() { echo "$(date +%T) $*"; }
keep() { tar -C $L -cf - "$@" | $SSHC "mkdir -p /var/tmp/tardis2-runlogs && tar -C /var/tmp/tardis2-runlogs -xf -"; }
for n in ${R[@]}; do [ -e $L/t2-r$n ] && { say "t2-r$n exists"; exit 1; }; done
[ "$(cat /sys/kernel/kexec_crash_loaded)" = 1 ] || { say "kdump not armed"; exit 1; }
[ "$(ss -Htn state established '( sport = :2049 )' | wc -l)" = 0 ] || { say "a client is connected"; exit 1; }
[ "$(cat /sys/module/sunrpc/srcversion)" = $SRCV ] || { say "sunrpc is not $SRCV"; exit 1; }
[ "$(cat $P/svc_reply_tx_volatile)" = Y ] || { say "svc_reply_tx_volatile is not Y"; exit 1; }
[ "$(cat $P/svc_reply_tx_min_age_us)" = 0 ] || { say "svc_reply_tx_min_age_us is not 0"; exit 1; }
[ "$(cat $P/svc_reply_tx_discard)" = N ] || { say "svc_reply_tx_discard is not N"; exit 1; }
./settled.sh audit rest 2>&1 | tail -1 | grep -q 'the settled setting' || { say "not settled"; exit 1; }
trap 'echo Y > $P/svc_reply_tx_volatile; unset EXP_REPLY_TX_VOLATILE; ./settled.sh apply > /dev/null 2>&1; say "on exit: svc_reply_tx_volatile $(cat $P/svc_reply_tx_volatile), $(./settled.sh audit rest 2>&1 | tail -1)"' EXIT
ns() { nstat -az "$1" | awk -v k="$1" '$1 == k {print $2}'; }
setv() {	# n N|Y, before the run's mount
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

for r in ${R[0]}:N ${R[1]}:Y ${R[2]}:N ${R[3]}:Y; do
	IFS=: read -r n v <<< "$r"
	O=$L/t2-r$n
	[ "$(ss -Htn state established '( sport = :2049 )' | wc -l)" = 0 ] || { say "a client is connected"; exit 1; }
	setv $n $v
	say "t2-r$n (svc_reply_tx_volatile $v): framed READ pass"
	(
		for i in $(seq 3000); do [ -f $O/run/wire-sec.tsv ] && [ $(wc -l < $O/run/wire-sec.tsv) -ge 20 ] && break; sleep 0.2; done
		$SSHC "perf stat -a -x, -e uncore_imc/cas_count_read/,uncore_imc/cas_count_write/ -- sleep 5 2>&1" > $O/cli-mem.txt
	) &
	before
	../FLAMEGRAPH/186-read-pass-profile/frame.sh $n > $L/ab268-$n.out 2>&1
	wait
	say "t2-r$n $v: $(grep 'check:' $L/ab268-$n.out | sed 's/.*check: //')"
	say "t2-r$n $v: $(grep ' DMA ' $L/ab268-$n.out | sed 's/^t2-r[0-9]*: //')"
	say "t2-r$n $v: client memory $(awk -F, '/cas_count_read/ {r = $1} /cas_count_write/ {w = $1} END {printf "reads %.1f, writes %.1f GB/s", r * 1.048576 / 5 / 1000, w * 1.048576 / 5 / 1000}' $O/cli-mem.txt) | $(grep -E '^server CPUs busy' $O/run/summary.txt)"
	after $n $v
	setv $n Y
	keep t2-r$n ab268-$n.out ab268-$R0 || say "copy of t2-r$n to the client failed"
done
n=$(dmesg | sed -n "/zc-step vol-${R[0]}-N: start/,\$p" | grep -cE 'WARNING:|BUG:|Oops')
say "kernel warnings since the first run: $n"
say "ab268 all done"
