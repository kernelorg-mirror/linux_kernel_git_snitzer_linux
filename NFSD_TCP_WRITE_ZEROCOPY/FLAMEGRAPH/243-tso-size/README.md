# Round 243: the READ reply's skbs above 64 KiB

## Why

Mike, 2 December: "yes, start round 243 for the TSO size", from round
242's proposal.  Round 242 (t2-r2086, sunrpc FEAD): TCP/IP send is the
largest stage of a READ (32.26 us, 22.49 on nfsd's CPUs), and with the
NIC driver (11.23), the ACKs (3.20) and the free on the rings (7.02)
much of it is paid once an skb.  Both E1 ports have `tso_max_size`
65536: xeu sets `tso_max_segs` 256 but never `tso_max_size`, so the
kernel's legacy 64 KiB stands and a 256 KiB reply goes out in at least
four skbs.

Looked up first (round 242's README): round 09 raised the server's
GRO limits for WRITEs (nothing larger arrived); round 41 named the
client's TSO size for WRITEs.  Nothing on the server's TSO size.

## The change

[xeu-raise-the-TSO-size-to-256-KiB-with-tso_max_size.patch](xeu-raise-the-TSO-size-to-256-KiB-with-tso_max_size.patch),
after the rpmtree's fifteen (Release 17): `netif_set_tso_max_size()`
256 KiB at probe, behind `xeu.tso_max_size` (0444, 0 leaves 64 KiB).
What was read of xeu before it:

- `xeu_skb_tso()` sets `TX_SR_MD_H0_L3_LEN_CALC` and
  `TX_SR_MD_H0_L3_CSUM_CALC`: the card writes each segment's IP length
  and checksum, so an IPv4 skb above 64 KiB, whose IP total length is
  0 (BIG TCP), needs nothing else.  The integrity step checks it.
- `xeu_tx_tso()` builds each segment's descriptors itself; a 256 KiB
  skb at the 7740-byte MSS is 34 segments, (`XEU_TSO_MIN_TX_SR_DESCS`
  + 1) descriptors each plus the frags', about 221, within
  `XEU_TX_STOP_THRESH` (300).  512 KiB would not be, so 256 is the cap.
- The buffer descriptor's length is 20 bits.

Built with `build-kmod.sh` into `/var/tmp/zc-run-logs/xeu-243`: xeu
`472A716266D88909837422C` (the loaded one is the kernel's 4FE2).  The
ports' `gso_max_size` and `gso_ipv4_max_size` pick the size, so both
arms run on the same xeu: `settled.sh` holds them at `GSO_MAX` 65536,
and `EXP_GSO_MAX` holds a run (and apply) to another.

## What it runs

[ab243.sh](ab243.sh), sunrpc FEAD, client 559:

1. xeu 472A into `updates/`, one reload (rmmod, modprobe, both ports
   set up again and pinged, as round 205).
2. Integrity at 256 KiB, [verify243.sh](verify243.sh): round 205's
   fio verify without the volatile switch, a write, a clean read and a
   read with 0.05% loss for 5 s (large skbs retransmitted and cut
   again), with the bytes a TSO skb over the clean read.  Any verify
   error or new kernel warning stops the round.
3. READ passes at 64 and 256 KiB in turns, two each, with 8 s of the
   server's profile and the TSO skbs a READ in the same window.
4. IOPS at 64 and 256 KiB in turns, two each.
5. The WRITE pass at 256 KiB.
6. The kernel's own xeu back, `updates/` as before, GSO 64 KiB.

What would decide it: at 256 KiB fewer TSO skbs a READ, server CPU a
READ lower in both READ pairs, READ passes in the drives' spread, IOPS
no lower, the WRITE pass at 77.6 or more, no verify error and no new
warning.  READ GB/s stays the drives' (`HANDOFF-read-1126.md`).

## Results

**The reload (2 December, 02:22):** xeu 472A loaded from `updates/`,
both ports set up again and answering, `tso_max_size` 262144 on both;
the audit off the settled setting only in `xeu_release=17` (an xeu not
installed from its RPM).

**Integrity at 256 KiB, t2-r2087: it holds.**  Clean read: fio rc 0,
0 verify errors, 68.5 GB/s, 4,570,269 TSO skbs at 151,757 bytes each
on average (tx_bytes over TSO skbs, small skbs counted in the bytes;
at most 65,536 before), so skbs above 64 KiB went out.  Read with
0.05% loss for 5 s: rc 0, 0 verify errors, 31,335 segments
retransmitted, 68.1 GB/s.  No new kernel warning.  (The rates are this
job's, not a pass's.)

READ passes, each with the server's profile (us a READ) and the TSO
skbs in the same window:

| GSO | run | READ GB/s | drives a / b, GB/s each | server (nfsd, rings) | TSO skbs a READ, bytes each |
|---|---|---|---|---|---|
| 64 KiB | `t2-r2088` | 81.47, PASS | 9.9 to 10.1 / 10.4 to 10.5 | 108.66 (69.93, 38.72) | 4.66, 56,744 |
| 256 KiB | `t2-r2089` | 81.78, PASS | 10.2 to 10.3 / 10.1 to 10.2 | 102.13 (65.84, 36.29) | 1.68, 157,725 |
| 64 KiB | `t2-r2090` | 80.34, RERUN | 10.0 to 10.2 / 10.0 | 110.96 (71.56, 39.40) | 4.68, 56,565 |
| 256 KiB | `t2-r2091` | 80.62, RERUN | 10.0 to 10.1 / 10.1 to 10.2 | 104.25 (67.10, 37.15) | 1.70, 155,734 |

IOPS (`settled-iops.sh`), CPU a READ:

| GSO | run | M IOPS | server us | client us | p99 ms, ports a / b |
|---|---|---|---|---|---|
| 64 KiB | `t2-r2092` | 4.55 | 10.97 | 9.49 | 2.77 / 2.74 |
| 256 KiB | `t2-r2093` | 4.66 | 10.71 | 9.27 | 2.74 / 2.64 |
| 64 KiB | `t2-r2094` | 4.63 | 10.64 | 9.33 | 2.74 / 2.67 |
| 256 KiB | `t2-r2095` | 4.62 | 10.67 | 9.35 | 2.77 / 2.64 |

WRITE pass at 256 KiB: `t2-r2096`, 78.82 GB/s, PASS, no drive stepped
down, no new kernel warning.
