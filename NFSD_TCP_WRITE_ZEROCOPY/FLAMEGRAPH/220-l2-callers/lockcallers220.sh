#!/bin/bash
# lockcallers220.sh <n>: FLAMEGRAPH round 220, t2-r<n>'s nfsd L2 refills
# by leaf and caller, a READ: from l2g.data (one sample every 50000
# refills, call graphs), each sample's leaf function and, when the leaf
# is a lock or rwsem function, the first caller that is not one, so the
# lock is named by who takes it.  Into $L/t2-r<n>/lockcallers.txt.
L=/var/tmp/zc-run-logs; O=$L/t2-r${1:?lockcallers220.sh <n>}
R=$(awk '{print $2}' $O/prof-window.txt); S=$(awk '{print $4}' $O/prof-window.txt)
nice perf script --no-inline -i $O/l2g.data -F ip,sym 2>/dev/null | awk -v R=$R -v S=$S '
function lockish(f) { return f ~ /^_raw_spin|^queued_spin|^down_read|^__up_read|^up_read|^down_write|^up_write|^lock_sock|^release_sock|^__lock_sock|^_raw_read|^_raw_write|^rwsem|^mutex/ }
/^$/ { if (n) { leaf = st[1]; c = "-"; if (lockish(leaf)) for (i = 2; i <= n; i++) if (!lockish(st[i])) { c = st[i]; break }; k[leaf " <- " c]++; tot++ } n = 0; next }
{ n++; st[n] = $2 }
END { r = R / S * 8; for (x in k) printf "%.2f %s\n", k[x] * 50000 / r, x; printf "%.1f TOTAL\n", tot * 50000 / r }' | sort -k1,1gr > $O/lockcallers.txt
head -3 $O/lockcallers.txt
