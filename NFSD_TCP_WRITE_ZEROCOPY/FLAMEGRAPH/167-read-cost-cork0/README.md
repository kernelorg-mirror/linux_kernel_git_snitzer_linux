# Round 167: where the 14.4 µs a READ goes, autocorking off

Mike, 20 November: "profile where the 14.4 us per READ goes now".  The
IOPS setting since round 166 holds `net.ipv4.tcp_autocorking` at 0
(t2-r1270, r1271: 14.55 and 14.40 µs of the server's CPU a READ).  One
run of round 165's `profile-net.sh` (round 160's profile and stage
table, then the network by path), `t2-r1272`, set beside round 165's
t2-r1253 (autocorking 1, 14.9 µs).  Server sunrpc
`FF8835E8473FBC55068D0B9`, nfsd `78F201D2B9A190D3A538FA9`.

## The run

`t2-r1272`: 3.50 M IOPS (ports 1.76 / 1.73 M), p99 2.93 / 3.19 ms,
server busy 79%, **14.45 µs of the server's CPU a READ** (mpstat); 3.52
M READs a second in the 8 s window.  The samples total 17.17 µs a READ,
so every figure below is scaled by 14.45 / 17.17 (t2-r1253's by 14.90 /
17.43), as in round 165.

**Not READ work: XFS's inode GC on CPU 3.**  1.5% of the samples
(0.18 µs a READ) are `xfs_inodegc_worker` truncating unlinked files on
ring CPU 3 (`xfs_inactive_truncate`): the passes' large files, freed
in the background long after their unlink.  t2-r1253 had none.
Without it a READ costs **about 14.27 µs**.

## By stage, µs a READ

| stage | t2-r1253 (cork 1) | t2-r1272 (cork 0) | change |
|---|---|---|---|
| TCP/IP send | 2.18 | 1.82 | -0.36 |
| sunrpc (rtc, dispatch) | 1.66 | 1.62 | -0.04 |
| nfsd READ and XDR | 1.55 | 1.47 | -0.07 |
| TCP/IP receive | 1.42 | 1.38 | -0.04 |
| RPC receive (socket) | 1.40 | 1.27 | -0.13 |
| softirq (other) | 1.21 | 1.21 | 0 |
| skb and page free | 1.03 | 1.04 | +0.02 |
| XFS | 0.88 | 1.04 (0.86 without inodegc) | +0.16 |
| NIC driver (xeu) | 0.91 | 0.98 | +0.08 |
| block, NVMe, iomap | 0.91 | 0.86 | -0.05 |
| auth and creds | 0.56 | 0.53 | -0.03 |
| fh_verify, export, DRC | 0.55 | 0.53 | -0.02 |
| TCP ACK processing | 0.27 | 0.26 | 0 |
| workqueue | 0.21 | 0.22 | +0.01 |
| RPC send, IRQ, scheduler, other | 0.18 | 0.20 | +0.02 |
| **all** | **14.91** | **14.44** | **-0.47** |

## The network by path, µs a READ

| path | t2-r1253 | t2-r1272 | change |
|---|---|---|---|
| RX on the nfsd CPU (`process_backlog`) | 1.88 | 2.05 | +0.16 |
| TX of the reply (`tcp_sendmsg`) | 1.57 | 1.57 | 0 |
| softirq, other (`handle_softirqs`, unattributable with irqs off) | 1.37 | 1.35 | 0 |
| socket read of the call | 0.81 | 0.73 | -0.08 |
| RX on the ring CPU (`xeu_rx_poll`, RFS hand-off) | 0.78 | 0.77 | 0 |
| TX completion (`xeu_tx_poll`) | 0.63 | 0.79 | +0.16 |
| TSQ work on the rings | 0.56 | 0 | **-0.56** |
| RX at socket release | 0.24 | 0.21 | -0.03 |
| **network, all** | **7.86** | **7.48** | **-0.38** |

**Reading.**  Autocorking off took the TSQ work off the ring CPUs
(0.56 µs) and paid back about a third of it: a reply now goes to the
card as soon as it is written, so more of the sending happens inside
the ACK's receive on nfsd's CPU (`process_backlog` +0.16, its TCP send
0.05 to 0.11) and the card completes a few more, smaller sends (TX
completion +0.16, its skb frees 0.34 to 0.46 raw).  The network is
now 7.48 of the 14.27 µs (52%): 5.3 on nfsd's CPUs, 2.2 on the rings.
Outside it the largest are sunrpc 1.62, nfsd's READ and XDR 1.47, the
socket's RPC receive 1.27, XFS 0.86 and block/NVMe 0.86.
