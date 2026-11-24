# parked.awk: FLAMEGRAPH round 182, the rtc pool's parked count and its
# neighbours.  perf script -F comm,cpu,event,ip,sym (with callchains) on
# stdin; -v reads= (READs in the record's window) and either -v hz= (a
# cycles record at that frequency: us a READ) or -v ev=<event>:<period>
# (only samples of that event, each <period> events: events a READ).
# Only nfsd's CPUs (8-55), where the rtc work items run.
#
# Charged, by a sample's leaf and its caller (fr[1], fr[2]):
# - "counter <caller>": percpu_counter_add_batch, by who called it.  The
#   parked count is svc_rtc_after_process (svc_rtc_park() inlined) and
#   svc_rtc_unpark; nfsd's stats counters come from nfsd_finish_read,
#   nfsd_cache_lookup and nfsd_dispatch, the pool's sp_messages_arrived
#   from svc_xprt_recv_call.
# - "shard <leaf> < <caller>": the rtc pool's free lists (lwq_*, the
#   pool's get and free); "llist <leaf> < <caller>", the connection's
#   lock-free lists (its done list and send FIFO).
# - "own <leaf>": the park and unpark paths' own code, where the
#   connection's parked and parked_bytes atomics are.
# Then, for the park and the unpark adds, the CPUs their samples fall on
# and how many of the unpark's samples fall on a CPU that also parks.
function flush(   g, k) {
	if (!nf) return
	if (cpu >= 8 && cpu <= 55 && (ev == "" || evn ~ evre)) {
		tot++
		if (fr[1] == "percpu_counter_add_batch") {
			k = "counter " fr[2]; v[k]++
			if (fr[2] ~ /^(svc_rtc_after_process|svc_rtc_park)$/) pk[cpu]++
			else if (fr[2] == "svc_rtc_unpark") up[cpu]++
		} else if (fr[1] ~ /^(lwq_|__lwq_|svc_rtc_pool_get$|svc_rtc_pool_free_local$|llist_)/ &&
			   fr[2] ~ /^(svc_rtc_|lwq_|__lwq_)/) {
			v[(fr[1] ~ /^llist_/ ? "llist " : "shard ") fr[1] " < " fr[2]]++
		} else if (fr[1] ~ /^(svc_rtc_after_process|svc_rtc_park|svc_rtc_unpark|svc_rtc_release|svc_rtc_fast)$/) {
			v["own " fr[1]]++
		}
	}
	nf = 0
}
BEGIN {
	if (ev != "") { split(ev, e, ":"); evre = e[1]; per = e[2]; unit = "events a READ"; scale = per / reads }
	else { unit = "us a READ"; scale = 1e6 / hz / reads }
}
/^[^ \t]/ || /^ +[^ \t0-9a-f]/ {
	flush()
	# "comm [cpu] event: " (comm may hold spaces)
	if (match($0, /\[[0-9]+\]/)) cpu = substr($0, RSTART + 1, RLENGTH - 2) + 0
	evn = ""
	for (i = 1; i <= NF; i++) if ($i ~ /:$/) { evn = $i; break }
	next
}
/^[ \t]+[0-9a-f]+ / { nf++; fr[nf] = $2; sub(/\+0x.*/, "", fr[nf]); next }
/^$/ { flush() }
END {
	flush()
	printf "%s on nfsd's CPUs (8-55), %d READs in the window\n\n", unit, reads
	for (k in v) printf "%10.4f  %s\n", v[k] * scale, k | "sort -rn"
	close("sort -rn")
	printf "\n%10.4f  every sample on nfsd's CPUs\n", tot * scale
	np = nu = both = ub = 0
	for (c in pk) { np++; s = s " " c }
	for (c in up) { nu++; ut += up[c]; if (c in pk) { both++; ub += up[c] } }
	printf "\npark's adds on %d CPUs, unpark's on %d, %d of them both; %.0f%% of the unpark's samples on a CPU that parks\n", np, nu, both, ut ? 100 * ub / ut : 0
}
