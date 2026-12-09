# Round 266: pages reused early, again, on build 565

Mike, 9 December: "see what happens when you enable them like was used
for the artifact's \"pages reused early\"" (the artifact "NFS READs on
the E1 Mesh": 79.4 GB/s at 1.01 memory bytes a byte sent, 6 runs,
against the baseline's 81.6 at 1.15, 7 runs).

## Why

tardis2 booted build 565 on 9 December.  Its first passes (bring-up,
then `settled.sh apply`): WRITE t2-r2247 78.80 PASS, READ t2-r2248
77.61 FAIL, IOPS t2-r2249 4.63 M, READ again t2-r2250 79.01 FAIL, the
drives 98 to 100% busy at 9.6 to 10.0 GB/s each in both READs.  The
drives alone read 104.69 GB/s with local fio (`contrast-565a`, 13.04
to 13.13 a drive), as on 17 November (104.58) and 4 December (104.67):
round 264's mesh congestion, not the drives.

What was looked up: round 205 (`205-tx-volatile/README.md`) is the
"pages reused early" of the artifact: `svc_reply_tx_volatile` Y
(`620438ef6e15`, with the move at the fill, `275347d72de0`, folded),
`svc_reply_tx_min_age_us` 0, `svc_reply_tx_discard` N.  On build 552
and 553 it read 78.66 to 80.07 at 1.01 to 1.02 a byte, the drives'
reads in flight 14.6 to 15.3 against 13.5 to 14.3 at N; WRITE and IOPS
held (t2-r1793 78.83, t2-r1794 4.43 M).  Mike kept it at N on 27
November.  `settled.sh` audits all three at N, 0 and N since 9
December (`b66fdfbd7a8f`).  Build 565's own sunrpc (1C5F) carries the
switch; `svc_reply_tx_volatile_stats` is all zero at rest.

## What runs

[ab266.sh](ab266.sh), round 205's `ab-volatile.sh` on 565: round 186's
framed READ pass (`frame.sh`: the pass with the mesh's memory requests,
cache fills, DMA and the drives' reads in flight) in turns, N, Y, N, Y
(t2-r2251 to r2254), then at Y the WRITE pass (t2-r2255) and an IOPS
run (t2-r2256), and an IOPS run at N (t2-r2257).  The switch is set
through `step.sh` before each run's mount (it is read as a connection
is accepted), `EXP_REPLY_TX_VOLATILE` exported so that the run's own
`settled.sh apply` holds it, and N again after each Y run and on any
exit.  Beside each run: `TCPTxVolatileLost`, the switch's stats, the
server's retransmits and accepted connections.

## What would decide it

Whether 565 shows round 205's trade: at Y memory near 1.01 a byte
sent against about 1.15 to 1.2 at N, and the READ rate 2 to 3 GB/s
lower, the drives deeper in flight.  If Y reads as N or better on this
kernel, with WRITE at 77.6 or more and IOPS held, that is new and goes
to Mike; the switch stays at N unless he decides.  The frame (round
104): the drives read 104.69 alone today, the ports send 98.31 with
iperf3 `-Z`.

## Results

`/var/tmp/zc-run-logs/ab266.log`; the frame's columns from `frame.sh`.

| run | mode | what | result | DMA | server memory, a byte | cache fills | Send-Q / not sent | drives' reads in flight |
|---|---|---|---|---|---|---|---|---|
| t2-r2251 | N | READ | 77.15 FAIL | 154.3 | 91.3, 1.18 | 87.7 | 0.30 / 0.12 | 15.8 |
| t2-r2252 | Y | READ | 78.21 FAIL | 156.4 | 76.3, **0.98** | 88.7 | 0.29 / 0.14 | 15.2 |
| t2-r2253 | N | READ | 77.69 FAIL | 155.4 | 90.4, 1.16 | 87.7 | 0.32 / 0.16 | 15.4 |
| t2-r2254 | Y | READ | 79.00 FAIL | 158.0 | 78.7, **1.00** | 90.2 | 0.32 / 0.13 | 15.0 |
| t2-r2255 | Y | WRITE | 78.78 PASS, no drive stepped down | | | | | |
| t2-r2256 | Y | IOPS | 4.64 M (2.32 / 2.31), 1.14 / 2.77 ms; server 77%, client 89% | | | | | |
