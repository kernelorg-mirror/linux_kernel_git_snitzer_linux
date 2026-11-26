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

## The three passes (26 November, 17:50 to 18:07)

All PASS, no new kernel warning, settled after.

| run | measured | GB/s | rings a / b | nfsd's CPUs | client |
|---|---|---|---|---|---|
| t2-r1724 | server profiled | 81.80 | 30 / 33% | 26% | 64% |
| t2-r1725 | client profiled | 81.65 | 31 / 33% | 26% | 64% |
| t2-r1726 | framed | 82.07 | 32 / 34% | 27% | 64% |

Each drive 10.2 to 10.3 GB/s, the busiest 100%, in all three.

**The frame, against round 198's at 1024:**

| run | client RX ring | GB/s | DMA | server memory | a byte sent | cache fills | below TCP a socket | Send-Q a socket (not sent) | drives' reads in flight | client memory, reads / writes |
|---|---|---|---|---|---|---|---|---|---|---|
| `contrast-c1`, local fio alone | | 104.58 | 104.6 | 103.9 | | 106.3 | | | up to 64 | |
| `contrast-c2`, iperf3 `-Z` alone | | (wire 98.31) | 98.3 | 97.6 | 0.99 | 7.0 | | | | |
| t2-r1706 | 1024 | 82.58 | 165.2 | 109.7 | 1.33 | 94.4 | 0.18 MB | 0.61 MB (0.35) | 11.8 | (t2-r1710: 166.6 / 166.2) |
| **t2-r1726** | **256** | **82.07** | **164.1** | **123.1** | **1.50** | **94.0** | **0.26 MB** | **0.79 MB (0.36)** | **12.0** | **114.5 / 107.9** |

**The client, t2-r1725 against t2-r1705:** 103.7 us of CPU a READ
against 125.3; `memcpy` 35.8 against 51.7 (-31%), TCP/IP receive 49.4
against 66.1, mlx5 8.4 against 11.9.  What rises is what it sends,
nearly all ACKs: TCP/IP send 2.5 against 1.7 (+48%), ACK processing
0.4 against 0.2, the scheduler 5.7 against 4.7.

**The server, t2-r1724 against t2-r1704** (samples a READ; the shares
are what to read, as round 198 says): nfsd's CPUs 81.8 against 75.8,
the rings' 39.0 against 35.0; nfsd's TCP/IP receive 8.1 against 5.1,
ACK processing 4.1 against 3.6, skb and page free 7.0 against 4.7, the
rings' TCP/IP send 9.7 against 7.5, and `__fq_codel_dequeue` 2.6% of
the rings' samples, a frame not in t2-r1704's top.  The rings' CPUs
run 30 to 34% busy against 22 to 26%.

**What 256 changed on the server:** the client, copying faster, sends
more ACKs a READ, and the server takes them and sends sooner: more of
each socket's data waits below TCP (0.26 MB against 0.18) and in the
socket (0.79 against 0.61), and the server's memory carries 123.1 GB/s
against 109.7, 1.50 bytes a byte sent against 1.33, at the same cache
fills.  That is the limit Mike names: the bytes waiting to be sent
outgrow the cache, and the rate falls 0.5 to 1 GB/s.  (Why more ACKs
put more below TCP is not measured: likely TSQ's budget freed and
cwnd opened sooner.)

**The next round's candidates, from this:**

1. **Fewer bytes below TCP a socket:** `tcp_limit_output_bytes` under
   the settled 256 KiB (128 KiB), not tried since the send bound came
   in (round 105 swept 256 KiB to 4 MiB on the base before it; round
   106's 128 KiB was the send bound, not TSQ).  A setting
   (`EXP_TCP_LOB`), A/B'd at 256 with the server's memory and the
   sockets' queues beside the rate.
2. **The client's ACKs:** count them a READ at 256 and 1024 and see
   whether fewer (the client's delayed ACK, its quickack) take back
   what the server pays for them, without slowing the window.
