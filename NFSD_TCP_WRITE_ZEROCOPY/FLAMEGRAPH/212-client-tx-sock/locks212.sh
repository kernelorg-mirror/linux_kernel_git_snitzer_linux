cd /dev/shm
perf script -i zc-c161-1871.data --symfs=/dev/shm/symfs212 --kallsyms=/proc/kallsyms --no-inline -F comm,cpu,ip,sym 2>/dev/null | awk '
function flush(   i, leaf, k, who, path, c) {
  if (n == 0) return
  leaf = fr[1]
  if (leaf !~ /^(_raw_spin_lock|_raw_spin_lock_bh|_raw_spin_lock_irqsave|_raw_spin_lock_irq|queued_spin_lock_slowpath|native_queued_spin_lock_slowpath|__pv_queued_spin_lock_slowpath)$/) { n = 0; return }
  for (k = 2; k <= n && fr[k] ~ /spin_lock|queued_spin/; k++) ;
  who = fr[k]
  c = (comm ~ /^kworker/) ? "kworker" : (comm ~ /^fio/ ? "fio" : (comm ~ /^swapper/ ? "idle" : comm))
  path = ""
  if (who == "sch_direct_xmit" || who == "__dev_queue_xmit" ) {
    for (i = k; i <= n; i++) {
      if (fr[i] ~ /^(__tcp_send_ack|tcp_send_ack|tcp_send_delayed_ack)$/) { path = "ACK " fr[i]; break }
      if (fr[i] == "tcp_tsq_handler" || fr[i] == "tcp_tasklet_func" || fr[i] == "tcp_tsq_workfn") { path = "TSQ " fr[i]; break }
      if (fr[i] == "tcp_release_cb") { path = "release_cb"; break }
      if (fr[i] == "xs_tcp_send_request") { path = "RPC send"; break }
      if (fr[i] == "tcp_sendmsg_locked" || fr[i] == "tcp_sendmsg") { path = "tcp_sendmsg other"; break }
      if (fr[i] ~ /retransmit|tcp_write_timer/) { path = "retransmit"; break }
      if (fr[i] == "tcp_v4_rcv" || fr[i] == "tcp_rcv_established") { path = "rx-driven " fr[i]; break }
    }
    if (path == "") path = "other " fr[k+1] "<" fr[k+2] "<" fr[k+3] "<" fr[k+4]
    q[who " | " path " | " c " | " leaf]++; qt++
  } else if (who == "release_sock" || who == "lock_sock_nested" || who == "__lock_sock" || who == "tcp_v4_rcv" || who == "tcp_add_backlog" || who == "sk_receive_skb") {
    path = ""
    for (i = k + 1; i <= n; i++) {
      if (fr[i] ~ /^(tcp_recvmsg|tcp_read_sock|tcp_sendmsg|tcp_sendmsg_locked|tcp_ioctl|xs_tcp_send_request|xs_read_stream|xs_stream_data_receive_workfn|tcp_close|tcp_shutdown|do_tcp_setsockopt|ip_rcv|__netif_receive_skb_core|net_rx_action|tcp_write_timer|tcp_delack_timer)$/ || fr[i] ~ /^(tcp_.*timer|xs_.*)$/) { path = fr[i]; break }
    }
    if (path == "") path = fr[k+1] "<" fr[k+2]
    s[who " | " path " | " c " | " leaf]++; st++
  }
  n = 0
}
/^[^ \t]/ { flush(); comm = $1; n = 0; next }
/^[ \t]+[0-9a-f]+ / { sym = $2; sub(/\+0x[0-9a-f]+$/, "", sym); fr[++n] = sym; next }
END { flush()
  printf "TXQ lock samples %d (%.3f us a READ)\n", qt, qt * 2.89e-5
  for (x in q) printf "%7d %.3f  %s\n", q[x], q[x] * 2.89e-5, x | "sort -rn | head -12"
  close("sort -rn | head -12")
  printf "SOCKET lock samples %d (%.3f us a READ)\n", st, st * 2.89e-5
  for (x in s) printf "%7d %.3f  %s\n", s[x], s[x] * 2.89e-5, x | "sort -rn | head -12"
}'
