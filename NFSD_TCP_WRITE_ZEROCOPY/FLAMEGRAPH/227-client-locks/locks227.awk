# locks227.awk -v reads=N -v hz=999: FLAMEGRAPH round 227.  Reads
# perf script -F comm,ip,sym of a call-graph profile; for each sample
# whose leaf is spin-lock code, the first frame up its chain that is not
# lock code is the lock's caller.  Prints us of CPU a READ (samples /
# hz / reads) by leaf, by caller, and by caller with its own caller.
function lockcode(s) {
	return s ~ /^(_raw_spin|__raw_spin|do_raw_spin|native_queued_spin|queued_spin|__pv_queued_spin|pv_queued_spin|lock_sock_nested$|__lock_sock$|_raw_read|_raw_write)/
}
function done_sample(   i, c, cc, k) {
	if (nf == 0) return
	total++
	if (lockcode(f[1])) {
		for (i = 2; i <= nf && lockcode(f[i]); i++) ;
		c = i <= nf ? f[i] : "?"; cc = i + 1 <= nf ? f[i + 1] : "?"
		k = f[1]; sub(/_slowpath$/, "_slowpath", k)
		nl++; leaf[f[1]]++; caller[c]++; pair[c " <- " cc]++
		lc[f[1] " | " c]++
	}
	nf = 0
}
/^[^ \t]/ { done_sample(); next }
/^[ \t]+[0-9a-f]+ / { nf++; f[nf] = $2; next }
/^$/ { done_sample() }
END {
	done_sample()
	u = 1e6 / hz / reads
	printf "spin-lock leaves %.3f us a READ (%.1f%% of the client's samples, idle included); READs %d\n", nl * u, 100 * nl / total, reads
	print "\nby leaf"
	for (k in leaf) printf "  %.3f  %s\n", leaf[k] * u, k | "sort -gr"
	close("sort -gr")
	print "\nby caller (the first frame that is not lock code)"
	for (k in caller) if (caller[k] * u >= 0.005) printf "  %.3f  %s\n", caller[k] * u, k | "sort -gr | head -40"
	close("sort -gr | head -40")
	print "\nby leaf and caller"
	for (k in lc) if (lc[k] * u >= 0.01) printf "  %.3f  %s\n", lc[k] * u, k | "sort -gr | head -40"
	close("sort -gr | head -40")
	print "\nby caller and its caller"
	for (k in pair) if (pair[k] * u >= 0.01) printf "  %.3f  %s\n", pair[k] * u, k | "sort -gr | head -50"
	close("sort -gr | head -50")
}
