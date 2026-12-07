# idle246.awk: perf script -F comm,cpu,ip,sym,symoff on stdin; -v reads=
# period= out=.  The samples stages.awk puts in the idle loop (under
# do_idle with no interrupt frame), split into k cycles a READ for
# nfsd's CPUs (8-55) and the rings' by what part of the idle loop they
# are in, by the frame just under do_idle, and by leaf with its offset
# (where in the function the sample landed: without pseudo-NMI, a
# sample taken with interrupts masked lands where they are unmasked).
# Writes out/idle-{nfsd,rings}.folded.
function grp(c) { return (c >= 8 && c <= 55) ? "nfsd" : "rings" }
function base(s) { sub(/\+0x[0-9a-f]+$/, "", s); return s }
function flush(   i, k, d, cl, ch, p) {
	if (!nf) return
	d = 0
	for (i = 1; i <= nf; i++) {
		if (base(fr[i]) ~ /^(el1_interrupt|el1h_64_irq|handle_softirqs|do_handle_IPI|gic_handle_irq)$/) break
		if (base(fr[i]) == "do_idle") { d = i; break }
	}
	if (!d) { nf = 0; return }
	g = grp(cpu); tot[g]++
	ch = d > 1 ? base(fr[d - 1]) : "(do_idle itself)"
	p = ""; for (i = 1; i < d; i++) p = p " " base(fr[i]) " "
	if (p ~ / schedule_idle /) cl = "schedule_idle (the switch out of idle's side)"
	else if (p ~ / tick_nohz_/) cl = "nohz tick stop and restart"
	else if (p ~ / (cpu_do_idle|arch_cpu_idle) /) cl = "arch_cpu_idle (WFI and its way out)"
	else if (p ~ / (default_idle_call|cpuidle_idle_call) /) cl = "default_idle_call, outside arch_cpu_idle"
	else if (p ~ / rcu_/) cl = "RCU"
	else if (p ~ / (menu_|cpuidle_)/) cl = "cpuidle governor"
	else cl = "do_idle, other (" ch ")"
	cls[cl, g]++; clset[cl] = 1
	chl[ch, g]++; chset[ch] = 1
	lf[fr[1], g]++; lfset[fr[1]] = 1
	k = ""; for (i = nf; i >= 1; i--) k = k (k == "" ? "" : ";") base(fr[i])
	fold[g, k]++
	nf = 0
}
/^[^ \t]/ { flush(); m = match($0, /\[[0-9]+\]/); cpu = substr($0, RSTART + 1, RLENGTH - 2) + 0; next }
/^[ \t]+[0-9a-f]+ / { fr[++nf] = $2; next }
/^$/ { flush() }
function table(title, set, arr,   s, n, i, j, t, key) {
	printf "%-60s %8s %8s\n", title, "nfsd", "rings"
	n = 0; for (s in set) { key[++n] = s }
	for (i = 1; i <= n; i++) for (j = i + 1; j <= n; j++)
		if (arr[key[j], "nfsd"] + arr[key[j], "rings"] > arr[key[i], "nfsd"] + arr[key[i], "rings"]) { t = key[i]; key[i] = key[j]; key[j] = t }
	for (i = 1; i <= n && i <= 30; i++)
		printf "%-60s %8.2f %8.2f\n", key[i], arr[key[i], "nfsd"] * kc, arr[key[i], "rings"] * kc
	print ""
}
END {
	flush()
	kc = period / 1e3 / reads
	printf "READs %d; idle loop k cycles a READ: nfsd CPUs %.2f, rings %.2f (period %d)\n\n", reads, tot["nfsd"] * kc, tot["rings"] * kc, period
	table("part of the idle loop, k cycles a READ", clset, cls)
	table("frame just under do_idle", chset, chl)
	table("leaf, with offset", lfset, lf)
	for (k in fold) { split(k, a, SUBSEP); print a[2], fold[k] > (out "/idle-" a[1] ".folded") }
}
