#!/bin/bash
# gaps.sh <n> [seconds]: FLAMEGRAPH round 195, the drives' idle gaps and
# what nfsd was doing (Mike, 25 November: "catch the drives' idle gaps
# and see what nfsd was doing").  A WRITE pass (write-check.sh <n>), and
# from the load's 6th second perf records every CPU for <seconds> (1):
# each drive command's issue and completion, nfsd's WRITE start and
# done, sunrpc's connection enqueue and dequeue and svc_process.
# gaps.py rebuilds each drive's exact depth from the commands and, for
# each gap, follows the WRITE that ended it back to where it was when
# the drive went empty.  The record goes in <run>/gaps/, perf.data is
# removed once its text is parsed.
set -u
n=${1:?run number}; secs=${2:-1}
D=$(cd "$(dirname "$0")" && pwd)
X=/home/serviceadmin/snitm/kernel/linux/NFSD_TCP_WRITE_ZEROCOPY/xeu-rig; cd "$X" || exit 1
. ./common.sh > /dev/null 2>&1
O=$L/t2-r$n; W=$O/run/wire-sec.tsv
[ -e $O ] && { echo "t2-r$n exists"; exit 1; }
[ "$(df --output=avail -k / | tail -1)" -gt 3000000 ] || { echo "less than 3 GB free on /"; exit 1; }
(
	for i in $(seq 3000); do [ -f $W ] && [ $(wc -l < $W) -ge 6 ] && break; sleep 0.2; done
	mkdir -p $O/gaps
	perf record -a -m 8192 -q -o $O/gaps/perf.data \
		-e block:block_rq_issue -e block:block_rq_complete \
		-e nfsd:nfsd_write_start -e nfsd:nfsd_write_done \
		-e sunrpc:svc_xprt_enqueue -e sunrpc:svc_xprt_dequeue -e sunrpc:svc_process \
		-- sleep $secs > $O/gaps/perf-record.txt 2>&1
) &
pp=$!
./write-check.sh $n
wait $pp
cd $O/gaps || exit 1
perf script -F comm,pid,cpu,time,event,trace -i perf.data > trace.txt 2> perf-script.txt
grep -iE 'lost|throttl' perf-record.txt perf-script.txt | head -3
python3 $D/gaps.py trace.txt $X > gaps.txt 2>&1
ls -l trace.txt | awk '{print "trace.txt", $5, "bytes"}'
rm -f perf.data
gzip -f trace.txt
cat gaps.txt
