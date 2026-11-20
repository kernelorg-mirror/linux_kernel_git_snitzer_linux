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
