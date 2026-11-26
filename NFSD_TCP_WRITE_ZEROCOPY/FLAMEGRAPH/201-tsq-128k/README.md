# FLAMEGRAPH round 201: tcp_limit_output_bytes at 128 KiB

Mike, 26 November: "start round 201 with the tcp_limit_output_bytes
128K A/B, then make The client's ACKs round 202".  From round 200
(`../200-read-profile-256/README.md`): with the client's RX rings at
256, the server holds more of each socket's data below TCP (0.26 MB
against 0.18 at 1024) and in the socket (0.79 against 0.61), and its
memory carries 1.50 bytes a byte sent against 1.33, the rate 0.5 to 1
GB/s lower.  TCP small queues bound the bytes a socket has below TCP
(`net.ipv4.tcp_limit_output_bytes`, 256 KiB on tardis2 since round
105, which swept 256 KiB to 4 MiB before the send bound came in; it
has not run under 256 KiB).

[ab-lob.sh](ab-lob.sh): round 186's `frame.sh` READ passes in turns,
256 KiB (A: t2-r1727, r1729) and 128 KiB (B, `EXP_TCP_LOB=131072`:
t2-r1728, r1730), the client's rings at the settled 256; the client's
memory, the CPUs busy and the server's retransmissions beside each.
`settled.sh apply` puts 256 KiB back after each B pass.

## Result (26 November, 18:10 to 18:31): 128 KiB saves the rings

All PASS, no new kernel warning, 131072 read back during each B
load, the settled setting after.

| run | TSQ | GB/s | server memory | a byte sent | cache fills | below TCP a socket | Send-Q a socket (not sent) | drives' reads in flight | rings a / b | nfsd's CPUs | client memory, reads / writes | server retransmits |
|---|---|---|---|---|---|---|---|---|---|---|---|---|
| t2-r1727 | 256 KiB | 82.34 | 122.8 | 1.49 | 93.9 | 0.27 MB | 0.81 MB (0.35) | 11.6 | 30 / 33% | 26% | 120.9 / 116.9 | 0 |
| t2-r1728 | 128 KiB | 82.32 | 122.9 | 1.49 | 93.6 | 0.16 MB | 0.79 MB (0.42) | 11.4 | 25 / 28% | 25% | 118.8 / 112.6 | 0 |
| t2-r1729 | 256 KiB | 80.46 | 126.8 | 1.58 | 91.6 | 0.28 MB | 0.90 MB (0.44) | 9.8 | 34 / 35% | 26% | 113.8 / 104.6 | 4 |
| t2-r1730 | 128 KiB | 81.84 | 124.4 | 1.52 | 93.0 | 0.17 MB | 0.85 MB (0.46) | 10.8 | 26 / 28% | 25% | 119.3 / 113.0 | 2 |

- **The rings' CPUs run 26 to 28% busy at 128 KiB against 30 to 35%**
  in both pairs, nfsd's a point less.
- **What waits below TCP moves into the socket, not out of it:** 0.16
  to 0.17 MB below TCP against 0.27 to 0.28, the not sent 0.42 to 0.46
  against 0.35 to 0.44, the Send-Q as before; the memory a byte sent
  follows the run (1.49 to 1.58 on either side), as round 105 found:
  the limit sets where the bytes wait, not how many.
- **The rate is the runs' spread** (82.32 and 81.84 against 82.34 and
  80.46); t2-r1729's slow pass had every sign of the memory limit at
  once: the Send-Q up, 1.58 bytes a byte, the drives 9.8 deep.

Mike, 26 November: "the server cpu reduction on the rings is helpful
with 128K.  If the waiting in the socket can be reduced, that will be a
win overall".  The levers for the socket's wait are set out in the
report: the send bound under 1.5 MiB, `tcp_notsent_lowat`, the
client's ACKs (round 202), and the drain itself (X10).

## Step 2: the passes at 128 KiB, and settled

`passes-lob.sh`, 26 November, 18:36 to 18:46, 131072 read back during
each load; no new kernel warning:

| run | pass | result | p99 ms a; b |
|---|---|---|---|
| t2-r1731 | WRITE | 78.89 GB/s PASS, no drive stepped down | |
| t2-r1732 | IOPS, files written (TSQ held to 128 KiB over settled-iops's 1 MiB) | 3.89 M (1.94 / 1.96) | 2.77; 2.80 |
| t2-r1733 | IOPS, files kept | 3.95 M (1.99 / 1.96) | 2.77; 2.90 |

**Settled (Mike, 26 November: "yes, run WRITE and IOPS at 128K, then
settle it"):** `settled.sh` holds `net.ipv4.tcp_limit_output_bytes`
at 131072 on tardis2.  `settled-iops.sh` keeps its own 1 MiB (round
126), so the IOPS setting is as it was.

## Step 3: the send bound at 1.25 MiB

Mike, 26 November: "continue 201 with A/B for: Lower the send bound,
svc_rtc_send_max, from 1.5 MiB per connection to 1.25 MiB".  At 128
KiB below TCP each socket's 0.79 to 0.85 MB of Send-Q is about 0.42
not sent, 0.16 below TCP and 0.21 sent and awaiting the client's ACK,
all of it waiting on the NIC's drain; the bound is what a connection
may have promised at once, from each READ's submit.  Round 106 found
1 MiB slower than 1.5 (73.59 and 75.18 against 79.03, before the rtc
pass took a connection's next call), and nothing between has run;
rounds 187 to 189 found the drives' depth follows the transmit rate
however the bound counts, so a lower bound may cut the wait at no
cost in rate.  [ab-bound.sh](ab-bound.sh): framed READ passes, 1.5
MiB (A: t2-r1734, r1736) and 1.25 MiB (B: t2-r1735, r1737), at the
settled 128 KiB and the client's rings at 256.

## Step 3's result: 1.25 MiB halves the sockets' wait, the rate as before

26 November, 18:48 to 19:09; all PASS, no new kernel warning, the
bound read back during each load, the settled setting after.

| run | bound | GB/s | ports a / b | server memory | a byte sent | cache fills | below TCP a socket | Send-Q a socket (not sent) | drives' reads in flight | each drive | rings a / b | nfsd's CPUs | server retransmits |
|---|---|---|---|---|---|---|---|---|---|---|---|---|---|
| t2-r1734 | 1.5 MiB | 82.24 | 41.05 / 41.19 | 123.7 | 1.50 | 93.7 | 0.17 MB | 0.83 MB (0.47) | 10.7 | 10.2 to 10.3 | 27 / 28% | 27% | 9 |
| t2-r1735 | 1.25 MiB | 82.99 | 41.23 / 41.76 | 107.9 | 1.30 | 95.8 | 0.10 MB | 0.47 MB (0.24) | 12.6 | 10.3 to 10.5 | 23 / 26% | 28% | 150 |
| t2-r1736 | 1.5 MiB | 81.96 | 40.91 / 41.05 | 124.3 | 1.52 | 93.0 | 0.17 MB | 0.87 MB (0.51) | 10.6 | 10.2 to 10.3 | 26 / 30% | 26% | 0 |
| t2-r1737 | 1.25 MiB | 81.55 | 40.75 / 40.80 | 98.7 | 1.21 | 94.5 | 0.09 MB | 0.38 MB (0.20) | 14.3 | 10.2 to 10.3 | 23 / 26% | 29% | 62 |

- **The sockets' wait halves:** the Send-Q 0.38 to 0.47 MB a socket
  against 0.83 to 0.87, not sent 0.20 to 0.24 against 0.47 to 0.51,
  below TCP 0.09 to 0.10 against 0.17.
- **The memory a byte sent falls to 1.21 to 1.30 against 1.50 to
  1.52** (98.7 to 107.9 GB/s against 123.7 to 124.3), at or under what
  the client's rings at 1024 gave (1.33, t2-r1706).
- **The drives run deeper, 12.6 and 14.3 against 10.6 and 10.7:** the
  bound's budget, no longer spent on replies waiting for the NIC,
  goes to the drives, as rounds 187 to 189 wanted.
- **The rings' CPUs run 23 to 26% against 26 to 30%**; nfsd's a point
  or two more.
- **The rate is not moved: 82.99 and 81.55 against 82.24 and 81.96**
  (means 82.27 and 82.10).  In t2-r1737 the drives held 14.3 reads in
  flight yet read 10.2 to 10.3 GB/s each, against 12.6 for 10.3 to 10.5
  in t2-r1735: each read took longer, at less memory traffic, so the
  wait moved from the sockets to the drives.  The retransmissions (150
  and 62 against 9 and 0) are too few to cost the rate.

## Step 4: the passes at 1.25 MiB, and settled

`passes-bound.sh`, 26 November, 19:12 to 19:23, 1310720 read back
during each load; no new kernel warning:

| run | pass | result | p99 ms a; b |
|---|---|---|---|
| t2-r1738 | WRITE | 78.82 GB/s PASS, no drive stepped down | |
| t2-r1739 | IOPS, files written | 3.96 M (1.97 / 1.99) | 2.90; 2.87 |
| t2-r1740 | IOPS, files kept | 3.96 M (1.96 / 2.00) | 2.77; 2.87 |

The audit on the script's exit read one item BAD with the bound back
at 1572864, and the settled setting a minute later: the IOPS run's own
restore finishing after the trap's apply.

**Settled (Mike, 26 November: "yes, run WRITE and IOPS at 1.25 MiB,
then settle it"):** `settled.sh` holds `svc_rtc_send_max` at 1310720 on
tardis2; `settled-iops.sh` takes it too.
