# persec254.awk: round 238's sampler file to the drives' read GB/s each
# second (all eight summed); -v w= the epoch the 8 s window began.  The
# mean of the loaded seconds (over 60 GB/s) before the window, in it
# (w to w+8) and after it.
NR == 1 { next }
{ k = $1; if (!(k in seen)) { seen[k] = 1; ts[++nt] = k }; sec[k] += $4 }
END {
	for (i = 2; i <= nt; i++) {
		g = (sec[ts[i]] - sec[ts[i - 1]]) * 512 / (ts[i] - ts[i - 1]) / 1e9
		if (g <= 60) continue
		t = ts[i]
		if (w && t > w + 0.5 && t <= w + 8.5) { b += g; cb++ }
		else if (w && t <= w + 0.5) { a += g; ca++ }
		else { c += g; cc++ }
	}
	printf "drives by second: before the window %.2f (%d s), in it %.2f (%d s), after %.2f (%d s)", ca ? a / ca : 0, ca, cb ? b / cb : 0, cb, cc ? c / cc : 0, cc
}
