# FLAMEGRAPH round 200: the READ pass profiled with the client's rings at 256

Mike, 26 November: "settle the client's rx rings at 256 in
settled.sh, but we need to try to identify how to raise the rate
immediately.  512 and even 1024 enable a clear rate win for READ,
yielding that READ performance is a problem.  The immediate goal is to
consistently get over 83 GB/s READ.  So lets do a profile runs on both
the server and client and see if with 256 the client has revealed
some new area to explore as the next round".

Round 199 settled the client's RX rings at 256 entries (`settled.sh`'s
`CLI_RX_RING`): the READ pass reads 81.56 to 81.93 GB/s there against
82.70 and 82.72 at 1024 and 82.69 and 83.21 at 512, for the client's
CPU 99 us a READ against 119 and its memory 2.75 bytes a byte read
against 4.0.  Round 198 profiled both hosts at 1024 (t2-r1704 to
r1706).

[readprof-256.sh](readprof-256.sh): round 198's three passes at 256,
t2-r1724 (the server's stages), t2-r1725 (the client's) and t2-r1726
(framed, with the client's memory beside it).
