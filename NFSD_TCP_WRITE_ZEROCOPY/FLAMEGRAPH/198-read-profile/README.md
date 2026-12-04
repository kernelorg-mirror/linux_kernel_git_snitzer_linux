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

## The three passes (26 November, 06:27 to 06:44): round 186 again

All PASS, no new kernel warning, settled after.

| run | measured | GB/s | each drive | busiest drive | rings a / b | nfsd's CPUs | client |
|---|---|---|---|---|---|---|---|
| t2-r1704 | server profiled | 82.38 | 10.2 to 10.4 | 100% | 23 / 23% | 26% | 79% |
| t2-r1705 | client profiled | 82.72 | 10.3 to 10.4 | 100% | 25 / 23% | 26% | 78% |
| t2-r1706 | framed | 82.58 | 10.2 to 10.4 | 100% | 22 / 26% | 22% | 78% |

The frame, beside round 186's and the contrast runs (the full table
is round 186's):

| run | drives GB/s | DMA | memory | a byte sent | cache fills | below TCP a socket | Send-Q a socket | drives' reads in flight |
|---|---|---|---|---|---|---|---|---|
| `contrast-c1`, local fio alone | 104.58 | 104.6 | 103.9 | | 106.3 | | | up to 64 |
| `contrast-c2`, iperf3 `-Z` alone | (wire 98.31) | 98.3 | 97.6 | 0.99 | 7.0 | | | |
| t2-r1618 (round 186) | 82.28 | 164.6 | 107.9 | 1.31 | 94.4 | 0.18 MB | 0.64 MB | 11.7 |
| **t2-r1706** | **82.58** | **165.2** | **109.7** | **1.33** | **94.4** | **0.18 MB** | **0.61 MB** | **11.8** |

**The client**, t2-r1705 against t2-r1617: 125.3 us of CPU a 256 KiB
READ against 125.9; TCP/IP receive 66.1 against 66.6, the NFS client
24.5 against 24.6, mlx5 11.9 against 12.2, `memcpy` 51.7 (41%)
against 51.9.

**The server**, t2-r1704, charged to stages (perf's samples overstate
nfsd's CPUs about twice and the rings' three times against mpstat, so
the shares are what to read): of 110.8 us sampled a READ, TCP/IP send
23.5% (nfsd 18.5, the rings 7.5), softirq 13.9% (mostly the rings'),
xeu 11.3%, block and NVMe 7.6%, sunrpc 6.9%.  The rings' leaves are
mostly where interrupts are enabled again (`handle_softirqs` 26%,
`_raw_spin_unlock_irqrestore` 9%): without pseudo-NMI, time with
interrupts off is charged there.

**Nothing has moved since round 186, and the drives are not the
limit** (Mike, 26 November): alone they read 104.58 GB/s and the
ports send 98.31; their 100% busy at 10.3 GB/s a drive is a symptom.
What limits the READ pass is the memory under both devices at once:
165.2 GB/s of DMA on 109.7 GB/s of memory, the drives' writes landing
in the 32 MiB system cache and most of them evicted to DRAM before or
after the NIC reads them (round 192: 66.6 of 101.9 GB/s of the
memory's requests are those write-backs, nearly all dead replies),
the NIC's reads sharing the memory with them (round 191: about 10
GB/s a TX queue against iperf3's 22).  The host cannot drop a dead
line without writing it back (round 194, `dc ivac`); what would is
the E1's, `xeu-rig/XSIGHT-FOLLOWUP.md`'s X10, which Xsight has to
take up.

Round 186's two candidates: the drives' depth apart from the replies'
backlog was rounds 187 to 189 (each dropped: 61.59, 75.76 GB/s and
round 189's), more depth meaning more of the cache held and more
write-backs.  The client's mlx5 receive rings (48 channels of 1024
entries) have not been tried; they are the client's memory, not the
server's, which is where the limit is.
