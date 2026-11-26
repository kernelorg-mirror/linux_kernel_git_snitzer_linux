# FLAMEGRAPH round 199: the client's receive rings, and IOPS

Mike, 26 November: "please do an IOPS run to verify we're still over
4 M IOPS.  Then try the client's mlx5 receive rings A/B".

## Step 1: IOPS

`settled-iops.sh run nfs4k.sh <n>:96`, the server on EF5C (sunrpc),
nfsd 3B32, the client on round 168's stack (sunrpc 3CEC):

| run | M IOPS (ports) | p99 ms a; b | server busy | client busy |
|---|---|---|---|---|
| t2-r1707 | 3.77 (1.89 / 1.88) | 4.42; 3.98 | 71% | 83% |
| t2-r1708 | 3.95 (1.95 / 2.00) | 3.10; 2.87 | 76% | 85% |
| t2-r1709 | 3.96 (1.97 / 2.00) | 2.93; 2.83 | 77% | 85% |

No new kernel warning, settled after each.  t2-r1707 was the first
run after its files were written (the READ passes since round 184 had
replaced them); the two on kept files read 3.95 and 3.96, inside round
184's 3.93 to 4.04 on the same stacks (t2-r1602 to r1604, 4.00 the
mean of the first two) but under 4.0 here.

**What brought IOPS to 4.0 M was round 184** (not 187, the READ
pass's drive depth, reverted): sunrpc 3767, then EF5C, whose rtc pass
takes the connection's next call itself, up to four, so a call is
requeued a quarter as often (0.27 passes a call against BEBF's 1.01)
for 0.61 us less of the server's CPU a READ.  Every 4 KiB run kept on
the host (t2-r1000 on, 436 runs) shows the stretch: 3.83 M at most
before 24 November, then on 3767 and EF5C 4.08, 3.94, 4.04, 3.96, 3.93
and 3.98 (t2-r1591, r1593, r1602 to r1604, r1606), and 3.89 to 3.97 in
round 185's runs with probes on (t2-r1611 to r1615).  Two runs of
those reached 4.0; their mean is 3.99.  t2-r1708 and r1709 are inside
it.

## Step 2: the client's RX rings

Round 186's second candidate (t2-r1617, as t2-r1705 in round 198): the
client spends 41% of its 125 us a 256 KiB READ in `memcpy`, copying
the received data from DRAM into fio's buffers.  Its two mlx5 ports
have 48 channels of 1024 RX entries each (striding RQ, MTU 9000): far
more buffer than its LLC (60 MiB a socket) keeps.  `ab-rings.sh`:
READ passes with the rings at 1024 (A) and 256 (B) in turns, the
client's memory traffic and drops beside the rate.  `settled.sh` does
not audit the client's ring size, so the script puts 1024 back on any
exit and prints it.

## Step 2's result: 256 entries save the client a byte a byte

26 November, 15:57 to 16:20; all PASS, no new kernel warning, the
audit at the settled setting after.  Client memory is 5 s of the
client's `uncore_imc` CAS counts, reads and writes together; drops are
the client ports' `rx_out_of_buffer` and `rx_discards_phy`.

| run | client RX ring | GB/s | client busy | client us a READ | client memory | a byte read | client drops | server retransmits |
|---|---|---|---|---|---|---|---|---|
| t2-r1710 | 1024 | 82.70 | 78% | 118.7 | 332.8 | 4.02 | 1,125 | 1,127 |
| t2-r1711 | 256 | 81.60 | 64% | 98.7 | 225.9 | 2.77 | 4 | 4 |
| t2-r1712 | 1024 | 82.72 | 78% | 118.6 | 329.9 | 3.99 | 528 | 529 |
| t2-r1713 | 256 | 81.93 | 65% | 99.8 | 230.0 | 2.81 | 0 | 0 |

- **At 1024 the client's memory takes four bytes a byte read**, half
  reads and half writes (t2-r1710: 166.6 GB/s each): the NIC's write
  to DRAM, `memcpy`'s read of it, and the read and write-back of fio's
  buffer.  Only the first is the data's delivery; the rest is TCP's
  copy, which only placement by the NIC removes (`NVIDIA_DDP_RPC_NFS.md`,
  NVIDIA's firmware).
- **At 256 it takes 2.79 (-31%), and the client 99 us of CPU a READ
  against 119 (-17%):** more of the NIC's writes are still in the LLC
  when the copy reads them.  The drops all but end with it (0 and 4
  against 528 and 1,125), and with them the server's retransmissions.
- **The rate is 0.95 GB/s lower** (81.60 and 81.93 against 82.70 and
  82.72), both pairs alike.

Mike, 26 November: "256 is a solid advance to reduce client CPU and
leverage the cache more.. unfortunately it isn't able to translate to
a faster result yet.. but I think its the correct way forward ...
saving over a byte per byte is a big win".  Next (his "try rx 512
too"): `ab-rings-512.sh`, 512 and 256 in turns, t2-r1714 to r1717.

## Step 3: 512 entries against 256

`ab-rings-512.sh`, 26 November, 16:20 to 16:41; all PASS, no new
kernel warning.

| run | client RX ring | GB/s | client busy | client us a READ | client memory | a byte read | client drops | server retransmits |
|---|---|---|---|---|---|---|---|---|
| t2-r1714 | 512 | 83.21 | 73% | 110.4 | 300.4 | 3.61 | 2,390 | 2,390 |
| t2-r1715 | 256 | 81.56 | 63% | 97.2 | 220.5 | 2.70 | 41 | 42 |
| t2-r1716 | 512 | 82.69 | 73% | 111.1 | 299.1 | 3.62 | 74 | 74 |
| t2-r1717 | 256 | 81.69 | 64% | 98.6 | 222.6 | 2.72 | 0 | 1 |

All eight passes by ring size:

| client RX ring | passes | GB/s | client us a READ | client memory a byte read |
|---|---|---|---|---|
| 1024 (at rest) | 2 | 82.70, 82.72 | 118.7 | 4.0 |
| 512 | 2 | 83.21, 82.69 | 110.8 | 3.6 |
| 256 | 4 | 81.56 to 81.93 | 98.6 | 2.75 |

512 reads as 1024 does (t2-r1714's 83.21 is the spread, t2-r1716
82.69) for 7% less of the client's CPU and 0.4 bytes a byte less of
its memory; 256 saves 17% and 1.25 bytes a byte for about 1.1 GB/s.
Next (Mike: "run a WRITE check and IOPS at rx 256 and 512"):
`passes-rings.sh`, t2-r1718 to r1723.

## Step 4: the WRITE pass and IOPS at 256 and 512

`passes-rings.sh`, 26 November, 16:41 to 17:04; no new kernel warning,
the audit at the settled setting after each IOPS run.

| run | client RX ring | pass | result | p99 ms a; b | client drops | server retransmits |
|---|---|---|---|---|---|---|
| t2-r1718 | 256 | WRITE | 78.78 GB/s PASS | | 0 | 0 |
| t2-r1719 | 256 | IOPS, files written | 4.00 M (2.00 / 2.00) | 2.80; 2.80 | 0 | 2 |
| t2-r1720 | 256 | IOPS, files kept | 3.91 M (2.03 / 1.88) | 2.74; 3.26 | 0 | 3 |
| t2-r1721 | 512 | WRITE | 78.50 GB/s PASS | | 0 | 0 |
| t2-r1722 | 512 | IOPS, files written | 3.96 M (1.97 / 1.99) | 2.80; 2.93 | 0 | 3 |
| t2-r1723 | 512 | IOPS, files kept | 3.91 M (1.94 / 1.97) | 2.97; 2.90 | 0 | 1 |

Against 1024 (step 1, round 196): WRITE 78.79 to 78.92, IOPS 3.77
(files written), 3.95 and 3.96.  Neither size moves WRITEs or IOPS
outside their spread; the first run on written files is not low at
either (4.00 and 3.96 against 3.77 at 1024, one run each).

**Settled at 256 (Mike, 26 November: "settle the client's rx rings at
256 in settled.sh"):** `settled.sh`'s `CLI_RX_RING` 256, audited on
both client ports (`EXP_CLI_RX_RING` holds a run to another size),
set on the client with `ethtool -G` and at its boot by
`/etc/udev/rules.d/99-zc-rx-ring.rules` there (`udevadm test` runs it
for `ens3np0`).  This round's scripts put 1024 back at their end, as
it was settled when they ran: run again, they leave the client off
the setting.
