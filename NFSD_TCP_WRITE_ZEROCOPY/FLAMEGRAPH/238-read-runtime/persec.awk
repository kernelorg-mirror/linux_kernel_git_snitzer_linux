# persec.awk: rt238's samples-<n>.tsv to the drives' read GB/s each
# second (all eight summed), whole loaded seconds only (over 60 GB/s),
# then the mean of seconds 11-40, 41-50 and 51 on of the load.
NR == 1 { next }
{ k = $1; if (!(k in seen)) { seen[k] = 1; ts[++nt] = k }; sec[k] += $4 }
END {
	for (i = 2; i <= nt; i++) {
		g = (sec[ts[i]] - sec[ts[i - 1]]) * 512 / (ts[i] - ts[i - 1]) / 1e9
		if (g > 60) r[++n] = g
	}
	for (i = 1; i <= n; i++) {
		printf "%.1f ", r[i]
		if (i > 10 && i <= 40) { a += r[i]; ca++ }
		else if (i > 40 && i <= 50) { b += r[i]; cb++ }
		else if (i > 50) { c += r[i]; cc++ }
	}
	printf "\nloaded %d s | s11-40 %.2f", n, a / ca
	if (cb) printf " | s41-50 %.2f", b / cb
	if (cc) printf " | s51+ %.2f (%d s)", c / cc, cc
	printf "\n"
}
