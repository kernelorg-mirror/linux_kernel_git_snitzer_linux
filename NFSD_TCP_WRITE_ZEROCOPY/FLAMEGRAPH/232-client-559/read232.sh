#!/bin/bash
# read232.sh: FLAMEGRAPH round 232, one READ pass on client build 559,
# run four times back to back (Mike, 1 December: "yes, run the four
# READ passes, post each as it completes"), as round 229's notrim229.sh
# ran four on build 554 (t2-r2006 to r2009, 81.51 to 82.89).  One pass
# an invocation, so each is reported as it ends.  Each after an audit at
# rest; the line gives its rate, each port's drives and the client's CPU.
cd /home/serviceadmin/snitm/kernel/linux/NFSD_TCP_WRITE_ZEROCOPY/xeu-rig || exit 1
. ./common.sh > /dev/null 2>&1
G=$L/client-232; mkdir -p $G
say() { echo "$(date +%T) $*"; }
n=$(ls -d $L/t2-r[0-9]* 2>/dev/null | sed 's/.*t2-r//' | grep -E '^[0-9]+$' | sort -n | tail -1); n=$((n + 1))
[ -e $L/t2-r$n ] && { say "t2-r$n exists"; exit 1; }
./settled.sh audit rest > $G/audit-$n.txt 2>&1
tail -1 $G/audit-$n.txt | grep -q 'the settled setting' || { say "t2-r$n: $(tail -1 $G/audit-$n.txt); stop"; exit 1; }
./read-check.sh $n > $G/t2-r$n.log 2>&1
dr=$(grep -h 'drives of' $L/t2-r$n/run/drives.txt 2>/dev/null | sed 's/drives of \(.\) .*reading \([0-9.]* to [0-9.]*\).*/\1 \2/' | paste -sd',')
cb=$(awk '$1 == "Average:" && $2 == "all" {printf "%.1f%%", 100 - $NF - $6}' $L/t2-r$n/run/cli-mpstat.txt 2>/dev/null)
say "READ pass t2-r$n: $(grep 'read check' $G/t2-r$n.log | tail -1 | sed 's/.*read check: //') | drives $dr | client busy $cb"
