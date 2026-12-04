#!/bin/bash
# notrim256.sh <first run>: FLAMEGRAPH round 256, the READ passes after a
# WRITE pass that does not trim (Mike, 2 December: "yes, add the switch
# and run it").  After the WRITE passes of 15:59 and 20:29, both trimming
# all eight drives twice (write-check.sh's and twoport.sh's), every READ
# pass read 78.3 to 80.3 GB/s for some 35 minutes.  A READ pass for the
# state now, then the WRITE pass with TRIM=0 (neither trim), then six
# READ passes back to back: each pass's rate, each port's drives, and
# the minutes since the WRITE pass ended.
set -u
X=/home/serviceadmin/snitm/kernel/linux/NFSD_TCP_WRITE_ZEROCOPY/xeu-rig; cd "$X" || exit 1
. ./common.sh > /dev/null 2>&1
say() { echo "$(date +%T) $*"; }
n=${1:?notrim256.sh <first run number>}
for i in $(seq $n $((n + 7))); do [ -e $L/t2-r$i ] && { say "t2-r$i exists"; exit 1; }; done
drv() { grep -h 'drives of' $L/t2-r$1/run/drives.txt 2>/dev/null | sed 's/drives of \(.\) .*\(reading\|writing\) \([0-9.]* to [0-9.]*\).*/\1 \3/' | paste -sd','; }
read_pass() {
	./read-check.sh $n > $L/t2-r$n.notrim256 2>&1
	local m=$(( ($(date +%s) - ${wend:-$(date +%s)}) / 60 ))
	say "$1 READ t2-r$n: $(grep 'read check' $L/t2-r$n.notrim256 | tail -1 | sed 's/.*read check: //') | drives $(drv $n)${wend:+ | ended $m min after the WRITE pass}"
	n=$((n + 1))
}
read_pass baseline
TRIM=0 ./write-check.sh $n > $L/t2-r$n.notrim256 2>&1
say "WRITE TRIM=0 t2-r$n: $(grep -i 'write check' $L/t2-r$n.notrim256 | tail -1 | sed 's/.*write check: //') | drives $(drv $n)"
wend=$(date +%s); n=$((n + 1))
for i in 1 2 3 4 5 6; do read_pass "after-$i"; done
./settled.sh audit rest 2>&1 | tail -1
say "notrim256 all done"
