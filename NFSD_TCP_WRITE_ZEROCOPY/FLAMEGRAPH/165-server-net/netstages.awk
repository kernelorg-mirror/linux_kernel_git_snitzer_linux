# netstages.awk: the server's perf script -F comm,cpu,ip,sym on stdin;
# -v reads= hz= out=.  Each sample to a network path: the innermost
# frame from the leaf up that names one (a softirq taken inside
# tcp_sendmsg is the softirq's path); within it, to a step: the first
# frame from the leaf up that a step rule names.  Samples on no network
# path, and idle, are counted apart.  Prints us a READ by path and step,
# for nfsd's CPUs (8-55) and the rings' apart, and the leading leaves of
# each path to out/net-leaves.txt.
function grp(c) { return (c >= 8 && c <= 55) ? "nfsd" : "rings" }
function path(f) {
	if (f ~ /^xeu_tx_poll/) return "TX completion (xeu_tx_poll)"
	if (f ~ /^xeu_rx_poll/) return "RX on the ring CPU (xeu_rx_poll: driver, GRO, RFS hand-off)"
	if (f ~ /^process_backlog$/) return "RX on the nfsd CPU (process_backlog: IP, TCP)"
	if (f ~ /^(__release_sock|tcp_release_cb)$/) return "RX at socket release (backlog, ACKs, TSQ)"
	if (f ~ /^(tcp_sendmsg|tcp_sendmsg_locked)$/) return "TX of the reply (tcp_sendmsg)"
	if (f ~ /^(tcp_read_sock|tcp_recvmsg|tcp_recvmsg_locked|tcp_read_skb)$/) return "socket read of the call"
	if (f ~ /^(tcp_write_timer|tcp_delack_timer|tcp_keepalive_timer|tcp_write_timer_handler|tcp_delack_timer_handler|tcp_compressed_ack_kick|tcp_pace_kick)$/) return "TCP timers"
	if (f ~ /^(tcp_tasklet_func|tcp_tsq_handler|tcp_tsq_write|tcp_tsq_workfn)$/) return "TSQ (TCP small queues) work"
	if (f ~ /^(skb_defer_free_flush|net_tx_action)$/) return "deferred skb free, net_tx_action"
	if (f ~ /^(net_rx_action|handle_softirqs|__do_softirq)$/) return "softirq, other"
	if (f ~ /^(gic_handle_irq|el1_interrupt|do_handle_IPI|ipi_handler)$/) return "IRQ, IPI entry"
	return ""
}
function step(f) {
	if (f ~ /^(xeu_|dma_|iommu_|__iommu|arm_smmu)/) return "driver, DMA"
	if (f ~ /^(enqueue_to_backlog|rps_|get_rps_cpu|__smp_call_single_queue|smp_call_function|gic_ipi|ipi_|send_call_function|rps_trigger)/) return "RFS/RPS hand-off, IPI"
	if (f ~ /^(napi_gro|gro_|dev_gro|skb_gro|inet_gro|tcp4_gro|tcp_gro|napi_skb_finish|gro_normal|eth_type_trans|eth_get_headlen|napi_build_skb|__napi_build_skb|build_skb|napi_alloc|__netdev_alloc|skb_add_rx_frag|page_pool_alloc|page_pool_refill)/) return "skb build, GRO"
	if (f ~ /^(napi_consume_skb|__kfree_skb|kfree_skb|sk_skb_reason_drop|consume_skb|skb_release|tcp_wfree|__napi_kfree|napi_skb_cache|skb_free_head|page_pool_put|page_pool_return|napi_pp_put|kfree|kmem_cache_free|__slab_free|skb_attempt_defer)/) return "skb and page free"
	if (f ~ /^(tcp_ack|tcp_clean_rtx_queue|tcp_rate_|tcp_rtt_|tcp_cong|bictcp|cubictcp|tcp_newly_delivered|tcp_sacktag|tcp_rack|tcp_update_|tcp_ack_update)/) return "ACK processing"
	if (f ~ /^(tcp_send_ack|__tcp_send_ack|tcp_send_delayed_ack|__tcp_ack_snd_check|tcp_ack_snd_check)/) return "sending an ACK"
	if (f ~ /^(sk_reset_timer|mod_timer|__mod_timer|lock_timer_base|timer_delete|del_timer|internal_add_timer|tcp_schedule_loss|tcp_rearm_rto|tcp_set_xmit_timer|inet_csk_reset)/) return "timers"
	if (f ~ /^(__dev_queue_xmit|dev_queue_xmit|__dev_xmit_skb|sch_direct_xmit|dev_hard_start_xmit|qdisc_|codel|pfifo|fq_|netdev_pick_tx|netdev_core_pick_tx|validate_xmit|__netif_tx|netif_tx)/) return "qdisc, device queue"
	if (f ~ /^(ip_queue_xmit|__ip_queue_xmit|ip_finish|ip_output|ip_local_out|__ip_local_out|ip_send_check|neigh_|ip_rcv|ip_local_deliver|ip_protocol_deliver|ip_sublist|ip_list_rcv|__netif_receive|netif_receive|netif_rx|__netif_rx|ip_rcv_finish|ip_route|fib_|dst_|nf_hook|ipv4_)/) return "IP, route, netif"
	if (f ~ /^(tcp_v4_rcv|tcp_v4_do_rcv|tcp_rcv_established|tcp_data_queue|tcp_queue_rcv|tcp_event_data_recv|tcp_add_backlog|tcp_validate_incoming|tcp_v4_early_demux|inet_lookup|__inet_lookup|tcp_filter|sk_filter|tcp_try_coalesce|tcp_rcv_space|tcp_measure_rcv|tcp_grow_window|tcp_data_ready|sock_def_readable|svc_tcp_data_ready|tcp_check_space|tcp_new_space)/) return "TCP receive"
	if (f ~ /^(tcp_write_xmit|tcp_transmit_skb|__tcp_transmit_skb|tcp_push|__tcp_push|tcp_sendmsg|tcp_skb_entail|tcp_stream_alloc|tcp_mtu_probe|tcp_options_write|tcp_established_options|tcp_event_new_data|tcp_small_queue|tcp_tso|tcp_mss|tcp_current_mss|tcp_chrono|tcp_rate_skb|tcp_pacing|skb_splice_from_iter|skb_copy_to_page|skb_append_pagefrags|sk_stream|tcp_wmem|sk_page_frag|skb_page_frag)/) return "TCP send"
	if (f ~ /^(tcp_read_sock|tcp_recvmsg|tcp_cleanup_rbuf|tcp_rcv_space_adjust|skb_copy_datagram|__skb_datagram|simple_copy|tcp_read_done|tcp_recv_skb|svc_tcp)/) return "TCP socket read"
	if (f ~ /^(lock_sock|release_sock|__lock_sock|__release_sock|_raw_spin|queued_spin|spin_|do_raw_spin)/) return "locks (socket, spin)"
	if (f ~ /^(memcpy|__memcpy|__pi_memcpy|memset|__pi_memset|copy_|__arch_copy)/) return "memcpy, memset"
	if (f ~ /^(ktime_get|arch_counter|read_tsc|skb_mstamp|tcp_mstamp|tcp_clock|sched_clock)/) return "clock reads"
	if (f ~ /^(try_to_wake_up|wake_up|__wake_up|queue_work|__queue_work|kick_pool|insert_work|svc_rtc_|svc_xprt_enqueue)/) return "wakeups, work kicks"
	return ""
}
function flush(   i, s, p, st, g) {
	if (!nf) return
	idle = 0
	for (i = 1; i <= nf; i++) {
		if (fr[i] ~ /^(el1_interrupt|el1h_64_irq|handle_softirqs|do_handle_IPI|gic_handle_irq)$/) break
		if (fr[i] == "do_idle") { idle = 1; break }
	}
	nf0 = nf; nf = 0
	if (idle) return
	g = grp(cpu); tot[g]++; all++
	p = ""
	for (i = 1; i <= nf0; i++) { p = path(fr[i]); if (p != "") { pi = i; break } }
	if (p == "") { non[g]++; return }
	st = ""
	for (i = 1; i < pi; i++) { st = step(fr[i]); if (st != "") break }
	if (st == "") st = "(the path's own frame)"
	n[p, g]++; P[p] = 1; ps[p, st]++; S[p][st] = 1; net[g]++
	lf[p, fr[1]]++
}
/^[^ \t]/ { flush(); m = match($0, /\[[0-9]+\]/); cpu = substr($0, RSTART + 1, RLENGTH - 2) + 0; next }
/^[ \t]+[0-9a-f]+ / { s = $2; sub(/\+0x[0-9a-f]+$/, "", s); fr[++nf] = s; next }
/^$/ { flush() }
END {
	flush()
	u = 1e6 / hz / reads
	printf "READs in the window %d; us a READ from samples: all busy %.2f (nfsd %.2f, rings %.2f); network %.2f (nfsd %.2f, rings %.2f)\n\n", reads, all * u, tot["nfsd"] * u, tot["rings"] * u, (net["nfsd"] + net["rings"]) * u, net["nfsd"] * u, net["rings"] * u
	for (p in P) o[p] = n[p, "nfsd"] + n[p, "rings"]
	PROCINFO["sorted_in"] = "@val_num_desc"
	for (p in o) {
		printf "%-62s nfsd %5.2f  rings %5.2f  all %5.2f us  (%4.1f%% of busy)\n", p, n[p, "nfsd"] * u, n[p, "rings"] * u, o[p] * u, 100 * o[p] / all
		delete q; for (s in S[p]) q[s] = ps[p, s]
		for (s in q) if (q[s] * u >= 0.02) printf "      %-40s %5.2f us\n", s, q[s] * u
	}
	for (k in lf) { split(k, a, SUBSEP); LF[a[1]][a[2]] = lf[k] }
	for (p in LF) { printf "== %s\n", p > (out "/net-leaves.txt"); c = 0
		for (s in LF[p]) if (c++ < 15) printf "%7.3f us  %s\n", LF[p][s] * u, s > (out "/net-leaves.txt") }
}
