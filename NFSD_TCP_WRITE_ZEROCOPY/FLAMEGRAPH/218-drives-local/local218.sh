#!/bin/bash
# local218.sh: FLAMEGRAPH round 218 (Mike, 30 November: "yes, run local
# fio after round 217").  The READ pass reads about 79.6 GB/s on every
# client since 29 November, build 545 with 3CA0 included (t2-r1947,
# r1948), against 82.41 on that client on 28 November (t2-r1867); each
# drive reads 9.7 to 10.2 GB/s against 10.2 to 10.5.  Nothing on the
# server changed between.  So the drives on their own, no NFS: round
# 104's contrast.sh fio (the eight drives read locally, direct, 1 MiB,
# one reader a drive 16 deep, 18 s, with the mesh's memory traffic),
# twice, against its 104.58 GB/s of 17 November (contrast-c1), each
# drive's rate from its fio job.  Waits for round 217 to end.
cd /home/serviceadmin/snitm/kernel/linux/NFSD_TCP_WRITE_ZEROCOPY/xeu-rig || exit 1
. ./common.sh > /dev/null 2>&1
say() { echo "$(date +%T) $*"; }
until grep -q 'r545-217 all done\|the client did not come back\|; stop' $L/r545-217.out 2>/dev/null; do sleep 20; done
grep -q 'r545-217 all done' $L/r545-217.out || { say "round 217 did not end well; not running"; exit 1; }
for t in 218a 218b; do
	[ -e $L/contrast-$t ] && { say "contrast-$t exists"; exit 1; }
	./step.sh $L/local-218 contrast-$t ../FLAMEGRAPH/104-rx-cpus/contrast.sh $t fio > $L/local-218-$t.log 2>&1
	say "$(tail -1 $L/local-218-$t.log)"
	say "each drive GB/s: $(python3 -I -c "import json; print(' '.join('%s %.2f' % (j['jobname'], j['read']['bw_bytes'] / 1e9) for j in json.load(open('$L/contrast-$t/fio.json'))['jobs']))")"
	sleep 30
done
python3 -I -c "import json; print('contrast-c1 (17 November) each drive GB/s: ' + ' '.join('%s %.2f' % (j['jobname'], j['read']['bw_bytes'] / 1e9) for j in json.load(open('$L/contrast-c1/fio.json'))['jobs']))" 2>&1
./settled.sh audit rest 2>&1 | tail -1
say "local218 all done"
