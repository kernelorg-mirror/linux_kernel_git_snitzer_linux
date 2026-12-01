#!/bin/bash
# local232.sh: FLAMEGRAPH round 232, the eight drives read locally
# (Mike, 1 December: "yes, run the local fio read on the eight drives"),
# after both READ passes on client build 559 read below 81.0 (t2-r2021
# 79.01, r2023 80.10) with every drive at 9.9 to 10.2 GB/s and 100%
# busy.  Round 218's form: round 104's contrast.sh fio (each drive read
# locally, direct, 1 MiB, one reader 16 deep, 18 s, no NFS client), twice,
# against contrast-c1 (104.58 GB/s, 13.04 to 13.09 a drive) and round
# 218's 104.71.
cd /home/serviceadmin/snitm/kernel/linux/NFSD_TCP_WRITE_ZEROCOPY/xeu-rig || exit 1
. ./common.sh > /dev/null 2>&1
say() { echo "$(date +%T) $*"; }
client_free || { say "client not free; not running"; exit 1; }
for t in 232a 232b; do
	[ -e $L/contrast-$t ] && { say "contrast-$t exists"; exit 1; }
	./step.sh $L/local-232 contrast-$t ../FLAMEGRAPH/104-rx-cpus/contrast.sh $t fio > $L/local-232-$t.log 2>&1
	say "$(tail -1 $L/local-232-$t.log)"
	say "each drive GB/s: $(python3 -I -c "import json; print(' '.join('%s %.2f' % (j['jobname'], j['read']['bw_bytes'] / 1e9) for j in json.load(open('$L/contrast-$t/fio.json'))['jobs']))")"
	sleep 30
done
./settled.sh audit rest 2>&1 | tail -1
say "local232 all done"
