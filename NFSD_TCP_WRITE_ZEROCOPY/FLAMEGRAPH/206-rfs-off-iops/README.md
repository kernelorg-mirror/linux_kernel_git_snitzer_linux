# Round 206: RFS off for IOPS

Mike, 27 November: "while we wait for the gitlab kernel build, please
run the RFS-off A/B for IOPS".  Round 204 found nfsd's 48 work CPUs
(8 to 55) full, 13 to 14% of each in the NET_RX that RFS steers there
with an IPI a hand-off from the ring CPUs, while the 16 ring CPUs were
12 to 14% busy; round 203 found the level follows a call's wait in the
server's socket for its connection's pass.  RFS (32768, settled since
17 November, round 105) has not been measured off for IOPS since IOPS
was about 1 M.  Off (`EXP_RFS=0`), there is no flow table and no RPS:
TCP's receive stays on the ring CPU that took the frame.

[ab-rfs.sh](ab-rfs.sh): IOPS as every run since round 184
(`settled-iops.sh run nfs4k.sh <n>:96`), A (RFS 32768) and B (RFS off)
in turns, `settled.sh apply` without `EXP_RFS` after each B run and on
exit (settled-iops.sh's own apply keeps `EXP_*` it does not name).
Beside each, untraced ([ab-read.sh](ab-read.sh)): the client's
mountstats and both hosts' socket queues over the load's seconds 5 to
15 (round 203), the NET_RX softirqs and function-call IPIs by CPU group
(round 204), nfs4k.sh's mpstat, the flow table during the load and the
server's retransmits.

## The result: RFS off reads 4.34 and 4.42 M against 3.81 and 3.96

27 November 18:56 to 19:10, the settled setting before and after each
run (on exit: the settled setting, `rps_sock_flow_entries` 32768), no
new kernel warning.

| | t2-r1763 A | t2-r1765 A | **t2-r1764 B** | **t2-r1766 B** |
|---|---|---|---|---|
| RFS (flow table during the load) | 32768 | 32768 | **0** | **0** |
| fio M IOPS (ports) | 3.81 (1.94 / 1.87) | 3.96 (1.98 / 1.98) | **4.42 (2.21 / 2.21)** | **4.34 (2.20 / 2.14)** |
| completion ms mean, a / b | 1.37 / 1.42 | 1.35 / 1.34 | 1.21 / 1.21 | 1.21 / 1.24 |
| READs a second (client, untraced) | 3.84 M | 4.00 M | 4.48 M | 4.38 M |
| client queue / rtt / execute, us | 170 / 789 / 1118 | 176 / 809 / 1082 | 229 / 559 / 912 | 216 / 556 / 928 |
| wait in the server's socket, us | 377 | 493 | 223 | 190 |
| replies waiting to leave the server / on the client, us | 149 / 128 | 112 / 111 | 139 / 93 | 153 / 118 |
| work CPUs busy (sys, soft) | 96.5% (77.3, 19.2) | 98.8% (78.9, 19.9) | 92.9% (92.9, 0.0) | 90.6% (90.6, 0.0) |
| ring CPUs busy (sys, soft) | 13.9% (0.4, 13.2) | 13.4% (0.4, 12.8) | 43.6% (0.4, 42.9) | 43.5% (0.3, 42.8) |
| NET_RX a second, work / ring CPUs | 2.11 M / 1.26 M | 2.21 M / 1.25 M | 0 / 0.82 M | 0 / 0.83 M |
| function-call IPIs a second on the work CPUs | 2.11 M | 2.21 M | 0.07 M | 0.11 M |
| server retransmits | 1 | 1 | 0 | 1 |
| server busy / client busy | 76% / 83% | 77% / 85% | 81% / 90% | 79% / 90% |

- **RFS off reads 4.38 M IOPS on average against 3.89 M, 13% more**,
  and both B runs are above any run on the settled stack (3.89 to 4.08
  M).  The A runs are within that stack's spread (3.81 at its foot).
- **TCP's receive moved off the work CPUs**: no NET_RX on them and the
  IPIs nearly gone; the ring CPUs went from 13 to 14% busy to 43 to 44%.
- **The work CPUs are no longer full**: 91 to 93% busy, all of it in
  the passes, for 12% more READs a second.  The socket-lock contention
  and the receive's locality that RFS bought (round 105) do not show:
  the passes take no more of a CPU a READ.
- **The gain is the socket's wait**: a call waits 190 to 223 us in the
  server's socket against 377 to 493, nearly all of the round trip's
  fall (556 to 559 us against 789 to 809).
- **The client is next**: 90% busy against 83 to 85%, its queue 216 to
  229 us against 170 to 176.

RFS was settled for READ bandwidth (round 105), so whether it goes off
in `settled.sh` or only in `settled-iops.sh` (Mike: "RFS off could be
an IOPS only settled-iops.sh setting if READ bandwidth suffers") waits
on READ passes with it off; `settled-iops.sh` would then need
`-u EXP_RFS` in its closing apply.

## Step 2: READ passes with RFS off

[ab-rfs-read.sh](ab-rfs-read.sh) (Mike: "yes, run the READ pairs with
RFS off"): round 186's framed READ pass (`frame.sh`), A (RFS 32768)
and B (`EXP_RFS=0`) in turns, `settled.sh apply` without `EXP_RFS`
after each B pass and on exit, with the flow table during each load,
the client's memory (round 201), and the server's CPUs and
retransmits.

## Step 2's result: READ holds with RFS off, and RFS's retransmits go

27 November 19:12 to 19:35, every pass PASS with no new kernel
warning, the settled setting after (RFS 32768).

| run | GB/s | DMA | server memory | a byte sent | cache fills | below TCP a socket | Send-Q a socket (not sent) | drives' reads in flight |
|---|---|---|---|---|---|---|---|---|
| local fio alone (contrast-c1) | 104.58 | 104.6 | 103.9 | | 106.3 | | | up to 64 |
| iperf3 `-Z` alone (contrast-c2) | (wire 98.31) | 98.3 | 97.6 | 0.99 | 7.0 | | | |
| t2-r1742 (settled, round 201) | 82.19 | 164.4 | 96.7 | 1.18 | 94.6 | 0.09 MB | 0.35 MB (0.17) | 13.2 |
| t2-r1767 A | 79.77 | 159.5 | 86.6 | 1.09 | 91.3 | 0.07 MB | 0.32 MB (0.17) | 14.3 |
| t2-r1769 A | 81.66 | 163.3 | 96.1 | 1.18 | 94.3 | 0.08 MB | 0.36 MB (0.18) | 13.8 |
| **t2-r1768 B** | **81.54** | 163.1 | 96.3 | 1.18 | 94.5 | 0.08 MB | 0.35 MB (0.18) | 13.7 |
| **t2-r1770 B** | **82.90** | 165.8 | 105.9 | 1.28 | 96.1 | 0.10 MB | 0.44 MB (0.21) | 12.8 |

| beside the frame | t2-r1767 A | t2-r1769 A | t2-r1768 B | t2-r1770 B |
|---|---|---|---|---|
| server CPUs, rings a / rings b / nfsd | 21 / 22 / 28% | 24 / 24 / 28% | 31 / 31 / 20% | 31 / 33 / 20% |
| server retransmits | 348 | 1,307 | 1 | 1 |
| client memory, reads / writes | 113.1 / 109.9 GB/s | 116.3 / 111.3 | 115.5 / 111.1 | 120.9 / 114.7 |
| flow table during the load | 32768 | 32768 | 0 | 0 |

- **READ does not suffer with RFS off**: 81.54 and 82.90 GB/s (mean
  82.22) against 79.77 and 81.66 (80.72) at the settled RFS; the
  settled stack's passes read 81.3 to 82.3 at the client's 256 rings.
  The memory a byte sent is the same within the pair's spread (1.18
  and 1.28 against 1.09 and 1.18).
- **The receive moves to the ring CPUs here too**: 31 to 33% busy
  against 21 to 24%, nfsd's CPUs 20% against 28%.
- **The retransmits follow RFS**: 348 and 1,307 with it, 1 and 1
  without (round 201's passes at the settled RFS: 0 to 150).  Not yet
  understood (the steering's reordering, or the IPI hand-off's delay
  of the client's ACKs); without RFS they are near nil, which round
  205's volatile sends need, each retransmit there being a reset.

So RFS off is not an IOPS-only setting by READ: it reads 4.34 to 4.42 M
IOPS against 3.81 to 3.96 and keeps READ.  Settling it in `settled.sh`
(RFS 0 on tardis2) is Mike's, and takes the WRITE pass first: RFS was
settled with READ and WRITE alike in round 105.

## Step 3: the WRITE pass with RFS off

[write-rfs.sh](write-rfs.sh) (Mike: "yes, run the WRITE pass with RFS
off"): `write-check.sh` with `EXP_RFS=0`, t2-r1771, 27 November 19:37.
**78.73 GB/s, PASS**, no drive stepped down, no new kernel warning;
the flow table 0 during the load; the server's CPUs rings a 26%, rings
b 26%, nfsd 33%; 1 retransmit.  The WRITE passes at the settled RFS
read 78.76 to 78.92 (round 196).  The settled setting after, RFS 32768.

So RFS off passes all three: IOPS 4.34 and 4.42 M against 3.81 and
3.96, READ 81.54 and 82.90 GB/s against 79.77 and 81.66, WRITE 78.73.
Settling it (`settled.sh`'s `RFS_SETTLED` 0 on tardis2) is Mike's.

**Settled (Mike, 27 November: "yes, settle RFS off in settled.sh")**:
`settled.sh`'s `RFS_SETTLED` is 0 on tardis2 too (no flow table, no
RPS); `EXP_RFS=32768` holds a run to the old setting.  Applied at
19:45: the settled setting, `rps_sock_flow_entries` 0, every receive
queue's `rps_cpus` empty.

## Step 4: the level at the new setting

[confirm.sh](confirm.sh) `1772 1773 1774 1775` (Mike: "run a few more
IOPS runs to confirm the new level"): IOPS at the settled setting, RFS
off, with the A/B's captures; 27 November 19:45 to 20:00, the flow
table 0 during every load, no new kernel warning.

| run | fio M IOPS (ports) | READs a second | rtt | wait in the server's socket | work / ring CPUs busy | retransmits |
|---|---|---|---|---|---|---|
| t2-r1772 | 4.44 (2.19 / 2.25) | 4.49 M | 526 us | 174 us | 87.9 / 47.9% | 1 |
| t2-r1773 | 4.43 (2.18 / 2.25) | 4.49 M | 566 us | 214 us | 92.5 / 44.9% | 0 |
| t2-r1774 | 4.42 (2.24 / 2.18) | 4.48 M | 547 us | 209 us | 92.2 / 43.2% | 0 |
| t2-r1775 | 4.46 (2.22 / 2.24) | 4.52 M | 531 us | 213 us | 93.2 / 41.5% | 1 |

**With the A/B's two, six runs with RFS off read 4.34 to 4.46 M IOPS,
mean 4.42, sd 0.04** (on the settled stack before: 3.81 to 4.08, mean
3.95).  The client is 90 to 91% busy in all, its busiest CPU 96 to
99%, against 83 to 85% at RFS 32768: the client is likely the next
limit.
