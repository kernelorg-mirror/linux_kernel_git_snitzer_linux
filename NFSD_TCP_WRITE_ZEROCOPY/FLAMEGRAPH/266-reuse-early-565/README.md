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
| t2-r2257 | N | IOPS | 4.64 M (2.35 / 2.29), 1.13 / 2.77 ms; server 77%, client 89% | | | | | |

No new kernel warning in any run; the switch back at N after, and
`settled.sh` at the settled setting.  At Y every page sent was reused
but a few (768.5 M of 768.7 M, 185 k evicted), `sent_evicted` 0;
`TCPTxVolatileLost` +1 in the IOPS run at Y, retransmits +1 in
t2-r2254.

### The result: on build 565, Y reads faster, not slower

| | N (t2-r2251, r2253) | Y (t2-r2252, r2254) |
|---|---|---|
| READ, GB/s | 77.15, 77.69 | **78.21, 79.00** |
| memory, a byte sent | 1.18, 1.16 | **0.98, 1.00** |
| memory, GB/s | 91.3, 90.4 | 76.3, 78.7 |
| DMA, GB/s | 154.3, 155.4 | 156.4, 158.0 |
| drives' reads in flight | 15.8, 15.4 | 15.2, 15.0 |

- **Y reads 1.2 GB/s more (78.6 against 77.4 on average), in both
  pairs, with 13 GB/s less memory.**  Round 205 found the opposite on
  builds 552 and 553: N 80.86 to 82.42, Y 78.66 to 80.07, the drives
  deeper at Y.  Here N is slower than it was then (77.2 to 77.7, as
  this boot's t2-r2248 and r2250), Y about where it was, and the drives
  no deeper at Y.
- **The frame (round 104):** the drives read 104.69 alone today, the
  ports send 98.31 with iperf3 `-Z`; Y's 0.98 to 1.00 memory bytes a
  byte sent is iperf3's 0.99.  Neither mode reaches the 81.0 READ mark
  on this boot.
- **WRITE (78.78 PASS) and IOPS (4.64 M at both) hold at Y.**
- Two pairs, on one boot whose READs at N run 3 to 4 GB/s below round
  205's: whether N's loss on 565 is the mesh's state or the kernel's is
  not known.  The switch stays at N (settled) until Mike decides.

## Settled at Y (Mike, 10 December)

**Undone on 12 December:** N again on tardis2 (Mike: "I think we need
to switch settled to N for svc_reply_tx_volatile"), after round 268's
READs on build 573 (N 79.50, 76.34, 82.07 PASS; Y 75.26, 75.44).  See
[round 268](../268-passes-573/README.md).

"make sunrpc.svc_reply_tx_volatile settled at Y, its memory savings
are worthwhile": `settled.sh` holds it at Y on tardis2 since
`3befe0b758b5` (N elsewhere; min age 0 and discard N everywhere), and
`settled.sh apply` set it on build 565 with no client connected.  Its
passes are this round's Y runs: WRITE t2-r2255 78.78 PASS, READ
t2-r2252 and r2254 78.21 and 79.00 (below the 81.0 mark, as every N
pass on this boot).

## The passes at the settled Y (Mike, 10 December: "yes, run the WRITE, READ and IOPS passes at Y")

[passes266.sh](passes266.sh) from t2-r2258: the WRITE pass, the READ
pass (each once more on RERUN), then one IOPS run, at the settled
setting with the switch at Y.  Marks: WRITE 77.6, READ 81.0; IOPS
against 4.64 M (t2-r2256, r2257).

| run | pass | result |
|---|---|---|
| t2-r2258 | WRITE | 78.92 PASS, no drive stepped down, no new kernel warning |
| t2-r2259 | READ | 79.89 FAIL (below 80.0), no new kernel warning |
| t2-r2260 | IOPS | 4.56 M (2.25 / 2.31), 1.18 / 3.06 ms; server 77%, client 88% |

At the settled Y: WRITE holds (78.92), IOPS 4.56 M against 4.64 M in
both modes earlier the same night (one run, inside the 4.50 to 4.66 M
of earlier rounds), and READ 79.89, the best READ of this boot and
below the 81.0 mark as every READ on it in either mode (N 77.15 to
79.01), the drives 98 to 100% busy at 9.6 to 10.5 GB/s each against
13.0 to 13.1 alone.

READ again (Mike, 10 December: "run the READ pass again"): t2-r2261,
`read-check.sh` alone at the settled Y, **79.09 FAIL** (port a 38.90,
port b 40.19), no new kernel warning, the drives 99% busy at 9.6 to
10.2 GB/s each.  Two READ passes at the settled Y, 79.89 and 79.09,
both below 80.0.
