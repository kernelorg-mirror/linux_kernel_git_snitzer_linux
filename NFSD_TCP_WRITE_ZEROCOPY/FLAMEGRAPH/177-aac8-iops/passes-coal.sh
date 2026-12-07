#!/bin/bash
# passes-coal.sh: FLAMEGRAPH round 177, the WRITE and READ passes for
# the drives' interrupt coalescing in settled.sh and settled-iops.sh
# (Mike, 22 November: "yes, add threshold 3 to settled-iops.sh and run
# the passes", then "would be interesting to see what impact threshold
# of 3 has on the passes too").  write-check.sh and read-check.sh at
# the settled setting (coalescing 0) as t2-r1444 and r1445, the same
# two with EXP_NVME_COAL=0x0102 as r1446 and r1447, then settled.sh
# apply at rest (the passes' own apply after keeps their environment)
# and one IOPS run through settled-iops.sh, now at 0x0102, as r1448
# (174's iops.sh).  Every drive's feature 0x08 is printed after each.
set -u
X=/home/serviceadmin/snitm/kernel/linux/NFSD_TCP_WRITE_ZEROCOPY/xeu-rig; cd "$X" || exit 1
. ./common.sh > /dev/null 2>&1
say() { echo "$(date +%T) $*"; }
for n in 1444 1445 1446 1447 1448; do [ -e $L/t2-r$n ] && { say "t2-r$n exists"; exit 1; }; done
coal() { local d; for d in 0 1 2 3 4 5 6 7; do printf 'nvme%d=%s ' $d \
	"$(nvme get-feature /dev/nvme$d --feature-id=8 2>/dev/null | sed -n 's/.*Current value: *//p')"; done; }
rest() { ./settled.sh apply > /var/tmp/zc-run-logs/passes-coal-rest.txt 2>&1; say "rest: $(tail -1 /var/tmp/zc-run-logs/passes-coal-rest.txt); $(coal)"; }
trap rest EXIT
say "start: $(./settled.sh audit rest 2>&1 | tail -1); $(coal)"
./write-check.sh 1444; say "  coalescing $(coal)"
./read-check.sh 1445; say "  coalescing $(coal)"
EXP_NVME_COAL=0x0102 ./write-check.sh 1446; say "  coalescing $(coal)"
EXP_NVME_COAL=0x0102 ./read-check.sh 1447; say "  coalescing $(coal)"
rest
../FLAMEGRAPH/174-kernel-ee747d2/iops.sh 1448
say "passes-coal all done"
