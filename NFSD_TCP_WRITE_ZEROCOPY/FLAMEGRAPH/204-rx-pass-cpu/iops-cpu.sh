#!/bin/bash
# iops-cpu.sh <n> [<n> ...]: FLAMEGRAPH round 204 (Mike, 27 November:
# "find which CPU the receive pass runs on and what shares it").  The
# IOPS run of round 203 (settled-iops.sh run nfs4k.sh <n>:96), once a
# run number, with:
# - untraced, the load's seconds 5 to 16: /proc/interrupts and
#   /proc/softirqs at both ends (which CPUs take the drives' and the
#   ports' interrupts and the NET_RX and BLOCK softirqs), and the
#   client's mountstats at both ends (the READ rate and rtt, as round
#   203's step 2); nfs4k.sh's own mpstat covers seconds 8 to 18;
# - cpu-pass.bt from second 19 for 5 s: each work CPU's passes, their
#   wait from queueing, their parts, and its softirq and IRQ time.
set -u
X=/home/serviceadmin/snitm/kernel/linux/NFSD_TCP_WRITE_ZEROCOPY/xeu-rig; cd "$X" || exit 1
. ./common.sh > /dev/null 2>&1
H=$(cd ../FLAMEGRAPH/204-rx-pass-cpu && pwd)
say() { echo "$(date +%T) $*"; }
[ $# -ge 1 ] || { say "iops-cpu.sh <n> ..."; exit 1; }
for n in "$@"; do [ -e $L/t2-r$n ] && { say "t2-r$n exists"; exit 1; }; done
[ "$(cat /sys/kernel/kexec_crash_loaded)" = 1 ] || { say "kdump not armed"; exit 1; }
[ "$(cat /sys/module/sunrpc/srcversion)" = EF5C4F276ACB7ADF5A4CCA3 ] || { say "sunrpc is not EF5C"; exit 1; }
lo32() { python3 -I -c 'import sys; print(int(sys.argv[1], 16) & 0xffffffff)' $(awk -v s=$1 '$3 == s && $4 == "[sunrpc]" {print $1}' /proc/kallsyms); }
W1=$(lo32 svc_rtc_work); W2=$(lo32 svc_rtc_work_alt)
CLI='awk '\''/^device / {split($2, a, ":"); s = a[1]} $1 == "READ:" && s != "" {print s, $2, $8; s = ""}'\'' /proc/self/mountstats; sleep 10; awk '\''/^device / {split($2, a, ":"); s = a[1]} $1 == "READ:" && s != "" {print s, $2, $8; s = ""}'\'' /proc/self/mountstats'
for n in "$@"; do
	O=$L/t2-r$n
	[ "$(ss -Htn state established '( sport = :2049 )' | wc -l)" = 0 ] || { say "a client is connected"; exit 1; }
	./settled.sh audit rest 2>&1 | tail -1 | grep -q 'the settled setting' || { say "not settled"; exit 1; }
	say "t2-r$n: start"
	(
		W=$O/run/wire-sec.tsv
		for i in $(seq 3000); do [ -f $W ] && [ $(wc -l < $W) -ge 6 ] && break; sleep 0.2; done
		$SSHC "$CLI" > $O/cli-ms.txt 2>&1 &
		cat /proc/interrupts > $O/irq-0.txt; cat /proc/softirqs > $O/sirq-0.txt
		sleep 10
		cat /proc/interrupts > $O/irq-1.txt; cat /proc/softirqs > $O/sirq-1.txt
		for i in $(seq 3000); do [ $(wc -l < $W) -ge 19 ] && break; sleep 0.2; done
		BPFTRACE_MAX_MAP_KEYS=65536 bpftrace -q -e "$(cat $H/cpu-pass.bt) interval:s:5 { exit(); }" $W1 $W2 > $O/cpu-pass.txt 2>&1
		wait
	) &
	./settled-iops.sh run ../FLAMEGRAPH/108-4k-randread/nfs4k.sh $n:96 > $O.iops.out 2>&1
	wait
	say "t2-r$n: $(tail -1 $O.iops.out | sed 's/ | files.*//')"
	"$H/cpu-read.sh" $O | sed "s/^/$(date +%T) t2-r$n /"
	say "t2-r$n on exit: $(./settled.sh audit rest 2>&1 | tail -1)"
done
say "iops-cpu all done"
