# FLAMEGRAPH round 198: the READ pass profiled again

Mike, 26 November: "yes, collect a READ profile to pick the next
round", after WRITEs reached their mark at 256 KiB (round 196: 78.76
to 78.92 GB/s) and round 197 found no ACK to cut.  The marks:
reliably READ 83 GB/s, WRITE 78, 4 KiB READ IOPS 4.0 M.  READ stands at
82.08 (t2-r1698).

Round 186 profiled the READ pass on 24 November on the same server
stack (sunrpc EF5C, nfsd 3B32; nothing a READ takes has changed since,
and the wsize does not reach reads): the server not the limit (idle
22% on the rings' CPUs, 14% on nfsd's), the client 126 us of CPU a
256 KiB READ with `memcpy` 41% of it, and the drives' queues shallow,
2.1 to 2.6 reads in flight.  Rounds 187 to 189 tried the send bound
for the drives' depth (dropped: 61.59, 75.76 GB/s), and 190 to 194
traced a reply's transmit and the write-backs, which went to Xsight
as X10.

[readprof.sh](readprof.sh): three passes at `RUNTIME=55`, each
measured on its own, none of record: t2-r1704 with the server's
samples charged to stages (round 160's `stages.awk`, which round 186
did not use for the READ pass), t2-r1705 the client's (round 161's
`cstages.awk`, as t2-r1617), and t2-r1706 round 186's `frame.sh`.
