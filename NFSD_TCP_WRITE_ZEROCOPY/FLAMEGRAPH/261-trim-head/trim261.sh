#!/bin/bash
# trim261.sh <n>: FLAMEGRAPH round 261, step 1, a READ pass
# (read-check.sh <n>) with trim261.bt on tardis2 for 8 s from the load's
# 25th second (as prof-read.sh's window), nfsd's READs counted over the
# same 8 s, so that each count is a READ.  Probes cost the rings some
# CPU in the window: the pass's rate is recorded, not judged.
set -u
n=${1:?trim261.sh <run number>}
X=/home/serviceadmin/snitm/kernel/linux/NFSD_TCP_WRITE_ZEROCOPY/xeu-rig; cd "$X" || exit 1
. ./common.sh > /dev/null 2>&1
R=$X/../FLAMEGRAPH/261-trim-head O=$L/t2-r$n
say() { echo "$(date +%T) $*"; }
[ -e $O ] && { say "t2-r$n exists"; exit 1; }
reads() { awk '/^proc3 /{print $9}' /proc/net/rpc/nfsd; }
(
	W=$O/run/wire-sec.tsv
	for i in $(seq 3000); do [ -f $W ] && [ $(wc -l < $W) -ge 25 ] && break; sleep 0.2; done
	r0=$(reads); bpftrace -q $R/trim261.bt > $O.bt 2>&1; r1=$(reads)
	echo "reads $((r1 - r0))" > $O.btreads
) & sp=$!
./read-check.sh $n > $O.log 2>&1
wait $sp
mv $O.bt $O/trim261.txt; mv $O.btreads $O/trim-window.txt
R8=$(awk '{print $2}' $O/trim-window.txt)
say "t2-r$n: $(grep 'read check' $O.log | tail -1 | sed 's/.*read check: //')"
awk -v r=$R8 '/^@trims:/ {t=$2} /^@trim_bytes:/ {b=$2} /^@cloned:/ {c=$2} /^@frags_total:/ {f=$2} /^@expand_head:/ {e=$2} /^@clean_rtx:/ {k=$2} /^@tso_skbs:/ {s=$2}
	END {printf "a READ (%d READs in the window): TSO skbs sent %.2f, ACKs cleaning the queue %.2f, trims %.2f (%.0f KiB each, %.1f frags in the skb, %.0f%% still cloned), pskb_expand_head %.2f\n",
		r, s / r, k / r, t / r, t ? b / t / 1024 : 0, t ? f / t : 0, t ? 100 * c / t : 0, e / r}' $O/trim261.txt
