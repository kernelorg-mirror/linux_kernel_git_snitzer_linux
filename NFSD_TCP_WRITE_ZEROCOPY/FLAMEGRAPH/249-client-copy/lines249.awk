# lines249.awk: perf script -F event,ip,sym on stdin; -v reads= period=.
# Lines a READ by event, in memcpy, in the rest of the receive copy
# (__skb_datagram_iter, _copy_to_iter, simple_copy_to_iter) and
# elsewhere.
{ ev = $1; sub(/:$/, "", ev); s = $3
  k = s == "memcpy" ? "memcpy" : s ~ /^(__skb_datagram_iter|_copy_to_iter|simple_copy_to_iter|skb_copy_datagram_iter)$/ ? "copy, other" : "elsewhere"
  n[ev, k]++; evs[ev] = 1 }
END { for (e in evs) printf "%-36s memcpy %8.0f  copy, other %7.0f  elsewhere %8.0f  lines a READ (period %d)\n", e,
	n[e, "memcpy"] * period / reads, n[e, "copy, other"] * period / reads, n[e, "elsewhere"] * period / reads, period }
