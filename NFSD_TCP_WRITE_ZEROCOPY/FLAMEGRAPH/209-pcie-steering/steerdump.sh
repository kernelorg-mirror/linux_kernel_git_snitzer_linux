#!/bin/bash
# steerdump.sh: FLAMEGRAPH round 209, steps 1 and 2 (Mike, 28 November:
# "yes, do steps 1 and 2").  Builds steerdump/ against the running kernel,
# loads it once through step.sh (it prints at load and changes nothing the
# controllers act on), unloads it and keeps its lines and the drives' bus
# numbers in $LD.
cd "$(dirname "$0")/../../xeu-rig" || exit 1
L=/var/tmp/zc-run-logs; LD=$L/steerdump-209; mkdir -p $LD
say() { echo "$(date +%T) $*"; }
[ "$(cat /sys/kernel/kexec_crash_loaded)" = 1 ] || { say "kdump is not armed"; exit 1; }
n=$(ss -Htn state established '( sport = :2049 )' | wc -l)
[ "$n" = 0 ] || { say "$n NFS connections; stop the client first"; exit 1; }
cp ../FLAMEGRAPH/209-pcie-steering/steerdump/steerdump.c ../FLAMEGRAPH/209-pcie-steering/steerdump/Kbuild $LD/
make -s -C /lib/modules/$(uname -r)/build M=$LD modules > $LD/build.out 2>&1 || { say "build failed"; exit 1; }
for d in /sys/bus/pci/devices/*; do
	[ "$(cat $d/class)" = 0x010802 ] || continue
	r=$(basename $(dirname $(readlink -f $d))); echo "$(basename $d) root port $r $(cat /sys/bus/pci/devices/$r/secondary_bus_number 2>/dev/null) nvme $(ls $d/nvme 2>/dev/null)"
done > $LD/drives.txt
dmesg | grep -c steerdump > $LD/before.n
./step.sh $LD insmod insmod $LD/steerdump.ko || { say "insmod failed"; exit 1; }
./step.sh $LD rmmod rmmod steerdump
dmesg | grep 'steerdump ' | tail -n +$(( $(cat $LD/before.n) + 1 )) | sed 's/^\[[^]]*\] //' > $LD/dump.txt
say "$(wc -l < $LD/dump.txt) lines in $LD/dump.txt"
