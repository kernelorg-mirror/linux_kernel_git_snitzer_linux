# Round 165: the server's network stack, by path and step

Mike, 20 November: "profile the server's network stack cost next".
Round 160 put 47% of the server's CPU a 4 KiB READ in the network
stack.  `profile-net.sh 1253`: round 160's `profile.sh` run (its READs
now counted over the 8 s sampled), the client on round 164's stack,
then `netstages.awk` on the same samples.  Each sample goes to a path,
the innermost frame from the leaf up that names one (the reply's
`tcp_sendmsg`, the call's socket read, RX on the ring CPU in
`xeu_rx_poll`, RX on the nfsd CPU in `process_backlog`, the socket's
backlog at release, TX completion in `xeu_tx_poll`, TSQ, timers), and
within the path to a step (driver, GRO, RFS hand-off, IP, TCP receive,
ACK processing, sending an ACK, timers, qdisc, TCP send, socket read,
locks, copies, clock reads, skb and page free, wakeups).  This boot has
no pseudo-NMI: work done with interrupts off is charged to where they
come back on, mostly `handle_softirqs` itself.

## t2-r1253 (20 November, 01:45)

3.48 M IOPS (ports 1.76 / 1.72 M), p99 3.13 / 3.23 ms, server 81% busy:
14.90 us a READ by mpstat.  The samples (the READs over the same 8 s)
sum to 17.43 us: cycles sampled at a set frequency are not time on
this host, so the samples are scaled to the run's 14.90 (x 0.855).

The network stack is 9.20 of the samples' 17.43 us, **53%, 7.87 us a
READ** scaled (nfsd's CPUs 5.10, the rings' 2.77).  Round 160's 47%
counted softirq entry and the RFS hand-off's IPI apart.

| path | us a READ | of it |
|---|---|---|
| RX on the nfsd CPU (`process_backlog`: IP, TCP) | 1.88 | skb and page free 0.52, TCP receive 0.45, IP and netif 0.30, ACK processing 0.22, locks 0.13 |
| TX of the reply (`tcp_sendmsg`) | 1.57 | TCP send 0.59 (`skb_splice_from_iter`, skb allocation), locks 0.25 (the qdisc's), qdisc 0.21, IP 0.17, driver 0.15 |
| softirq, other | 1.37 | `handle_softirqs` itself 1.03 (work with interrupts off, unattributable without pseudo-NMI), the RFS IPI's send 0.20 |
| socket read of the call | 0.81 | TCP socket read 0.52, memcpy 0.09, locks 0.08; hardened usercopy's checks (`check_heap_object`, `__check_object_size`, `memblock_is_map_memory`) about 0.13 |
| RX on the ring CPU (`xeu_rx_poll`) | 0.78 | RFS hand-off 0.24 (`enqueue_to_backlog`), skb build and GRO 0.21, the backlog's lock 0.10 |
| TX completion (`xeu_tx_poll`) | 0.63 | skb and page free 0.34 (`tcp_wfree` 0.18, `skb_release_data` 0.11) |
| TSQ work (`tcp_tsq_workfn`, on the rings) | 0.56 | locks 0.17 (the socket's, contended), TCP send 0.12, qdisc 0.07 |
| RX at socket release | 0.24 | |

- **RFS's hand-off of each packet to nfsd's CPU costs about 0.55 us a
  READ** (`enqueue_to_backlog` and its lock on the ring CPU, the IPI's
  send), and the receive it hands off costs 1.88 more on nfsd's CPU.
- **Freeing skbs and pages is about 0.9 us** across the paths:
  received skbs on nfsd's CPU (0.52; `napi_pp_put_page`, and
  `get_pfnblock_migratetype`, pages going back to the page allocator,
  not to a pool), sent skbs on the rings (0.34).
- **TSQ defers sends to the rings at 0.56 us a READ**: TCP's small
  queues hold a socket to about 1 ms of its pacing rate (or two skbs)
  in flight, `tcp_limit_output_bytes` (1 MiB here) only capping that;
  the transmit completion's `tcp_wfree` then schedules `tcp_tsq_workfn`
  on the ring CPU, which takes the socket's lock against the work item.
- **The qdisc's root lock is about 0.25 us** on the reply's send; round
  135's `pfifo_fast` (lockless) saved nothing, though.
- **About 1 us is not seen**: `handle_softirqs`' own samples are work
  done with interrupts off.  A boot with pseudo-NMI would place it.
