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
