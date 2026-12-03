#!/bin/bash
# v42-264.sh: FLAMEGRAPH round 264, step 3's NFSv4.2 arm (Mike, 3
# December: "yes, enable NFSv4.2 for one loopback run and put it back").
# tardis2's nfsd serves NFSv3 alone (settled.sh's drop-in
# /etc/nfs.conf.d/zc-nfsv3-only.conf; Mike, 17 November), so check264.sh
# cannot mount 4.2.  This, with no NFS connection up:
# 1. moves the drop-in aside and restarts nfs-server: 4.2 served.
#    nfsdcld stays masked, so nfsd tracks no clients and says so.
# 2. waits out nfsd's 90 s grace period (an OPEN waits for its end).
# 3. ONLY=v42 check264.sh: the commit's build on NFSv4.2, LOCALIO off,
#    256 KiB and 1 MiB written and read back verified on the four
#    engines, probed, then the readers killed.
# 4. whatever step 3 did: settled.sh apply, which writes the drop-in
#    again and restarts nfs-server NFSv3 only, and must end in "the
#    settled setting" with NFSv4 off.
set -u
X=/home/serviceadmin/snitm/kernel/linux/NFSD_TCP_WRITE_ZEROCOPY/xeu-rig; cd "$X" || exit 1
R=$X/../FLAMEGRAPH/264-client-trips
C=/etc/nfs.conf.d/zc-nfsv3-only.conf
say() { echo "$(date +%T) $*"; }
back() {
	rm -f $C.round264
	AUDIT_CLIENT=0 ./settled.sh apply > /var/tmp/zc-run-logs/v42-264-apply.txt 2>&1
	say "put back: $(tail -1 /var/tmp/zc-run-logs/v42-264-apply.txt); nfsd serves $(cat /proc/fs/nfsd/versions); drop-in $([ -s $C ] && echo there || echo MISSING); nfsdcld $(pgrep -x nfsdcld > /dev/null && echo RUNNING || echo not running)"
}
[ "$(cat /sys/kernel/kexec_crash_loaded)" = 1 ] || { say "kdump not armed"; exit 1; }
[ "$(ss -Htn state established '( sport = :2049 )' | wc -l)" = 0 ] || { say "nfsd has connections: stop"; exit 1; }
grep -q -E ' nfs4? ' /proc/mounts && { say "tardis2 has an NFS mount: stop"; exit 1; }
a=$(AUDIT_CLIENT=0 ./settled.sh audit rest 2>&1 | tail -1); say "before: $a; nfsd serves $(cat /proc/fs/nfsd/versions)"
[[ "$a" == *"the settled setting"* ]] || exit 1
[ -s $C ] || { say "no $C"; exit 1; }
mv $C $C.round264 && systemctl restart nfs-server || { say "nfs-server did not restart"; back; exit 1; }
sleep 2
say "nfsd serves $(cat /proc/fs/nfsd/versions), $(cat /proc/fs/nfsd/threads) threads; nfsdcld $(pgrep -x nfsdcld > /dev/null && echo RUNNING || echo not running)"
grep -q -w -e '+4.2' /proc/fs/nfsd/versions || { say "4.2 is not served"; back; exit 1; }
# A restart leaves nfsd's threads on every CPU: apply places them again
# (and the rest of the setting) with NFSv4 held on.
EXP_NFSD_V4=on AUDIT_CLIENT=0 ./settled.sh apply > /var/tmp/zc-run-logs/v42-264-apply-v4.txt 2>&1
say "applied with NFSv4 held on: $(tail -1 /var/tmp/zc-run-logs/v42-264-apply-v4.txt); nfsd serves $(cat /proc/fs/nfsd/versions)"
grep -q 'the settled setting' <(tail -1 /var/tmp/zc-run-logs/v42-264-apply-v4.txt) && grep -q -w -e '+4.2' /proc/fs/nfsd/versions || { say "not the setting with 4.2"; back; exit 1; }
say "waiting 95 s for the grace period"
sleep 95
ONLY=v42 bash -x $R/check264.sh 2> /var/tmp/zc-run-logs/v42-264.xtrace; rc=$?
grep -v '^+' /var/tmp/zc-run-logs/v42-264.xtrace | tail -5
say "check264.sh ONLY=v42: exit $rc"
back
say "v42-264 done"
