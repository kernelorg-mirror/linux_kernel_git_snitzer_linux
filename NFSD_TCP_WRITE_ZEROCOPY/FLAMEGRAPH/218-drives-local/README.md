# FLAMEGRAPH round 218: the drives alone, and two framed READ passes

Mike, 30 November: "yes, run local fio after round 217", then "yes,
compare memory per byte against t2-r1867".  Every READ pass since 29
November reads 78.8 to 80.1 GB/s, each drive 9.7 to 10.2, on every
client (rounds 214, 216, 217), against 80.65 and 82.41 on 28 November
(t2-r1866, r1867), each drive 10.2 to 10.5; nothing on the server
changed between (round 217).

## The drives alone

[local218.sh](local218.sh): round 104's `contrast.sh fio` twice (the
eight drives read locally, direct, 1 MiB, one reader a drive 16 deep,
18 s, no NFS client connected), against its run of 17 November.

| run | drives GB/s | each drive GB/s | memory GB/s (a byte) | cache fills GB/s |
|---|---|---|---|---|
| `contrast-c1`, 17 November | 104.58 | 13.04 to 13.09 | 103.9 (0.99) | 106.3 |
| `contrast-218a` | 104.71 | 13.07 to 13.11 | 103.2 (0.99) | 106.2 |
| `contrast-218b` | 104.71 | 13.07 to 13.11 | 103.1 (0.98) | 106.1 |

**The drives are as they were.**  In a READ pass they read 10 GB/s
each because the NFS path holds them there, not because they are
slower.

## Two READ passes framed (t2-r1950, r1951)

Round 186's `frame.sh`, the same as t2-r1866 and r1867 ran (round
210's base): one read-check.sh, and from the load's 20th second 5 s
of the mesh's memory requests and cache fills, the server's NFS
sockets and the drives' reads in flight.  The client on build 554's own
modules.

| run | READ GB/s | DMA | memory GB/s | memory a byte | cache fills | below TCP / Send-Q / not sent, MB a socket | drives' reads in flight |
|---|---|---|---|---|---|---|---|
| `t2-r1866`, 28 Nov | 80.65 | 161.3 | 89.0 | 1.10 | 93.1 | 0.09 / 0.35 / 0.19 | 14.7 |
| `t2-r1867`, 28 Nov | **82.41** | 164.8 | 98.5 | 1.20 | 95.2 | 0.09 / 0.41 / 0.25 | 13.9 |
| `t2-r1950` | 80.09 | 160.2 | 98.5 | 1.23 | 93.9 | 0.09 / 0.36 / 0.17 | 14.5 |
| `t2-r1951` | 79.76 | 159.5 | 95.4 | 1.20 | 92.6 | 0.08 / 0.34 / 0.16 | 14.9 |

Beside round 104's contrast (the frame of AGENTS.md): the drives read
104.58 alone and the ports send 98.31 with iperf3 `-Z`; with both at
once, no NFS between, they share about 116 GB/s of DMA and 123 of
memory.  The READ pass carries 160 to 165 GB/s of DMA (the drives'
writes and the NIC's reads) on 89 to 99 GB/s of memory.

**Memory a byte does not separate them.**  t2-r1950 moved as much
memory as t2-r1867 (98.5 GB/s, 1.23 a byte against 1.20) and read 2.3
GB/s less; t2-r1866, at the lowest memory a byte (1.10), read 80.65.
Cache fills, the sockets' queues and the drives' reads in flight are
within the same ranges in all four.  t2-r1867 stands apart only in its
rate and a deeper Send-Q (0.41 MB a socket against 0.34 to 0.36).

## So

Nothing found makes the passes since 29 November different from t2-r1866
and r1867: not the client (round 217), the server's setting or
modules, the drives, the rsize, or memory a byte.  Of the two framed
passes on 28 November, one read 80.65, just above today's 78.83 to 80.09;
t2-r1867's 82.41 is most likely the high end of the READ pass's spread,
not a lost state.  Earlier passes spread as widely: round 136's read
79.27 to 82.24 (77.84 once), rounds 179 to 182's 81.65 to 82.52.  Ten
passes since 29 November, all 78.83 to 80.09, sit at the low end of that
spread; whether something keeps them there was not found, and the
round leaves it open.
