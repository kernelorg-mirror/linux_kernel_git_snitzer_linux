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

The script then put the kernel's own xeu back (03:04, both ports
answering, the settled setting, no new kernel warning), which the keep
below undid with a second reload; a script for a change likely to be
kept now leaves it loaded and goes back only on a failure or a drop.

## Conclusion

At 256 KiB a READ reply goes out in 1.7 TSO skbs of about 156 KB
instead of 4.7 of about 57 KB, and the server takes 6.53 and 6.71 us
less CPU a READ in the two pairs (102.13 and 104.25 against 108.66 and
110.96; nfsd's CPUs 4.1 and 4.5 us, the rings 2.4 and 2.3): TCP/IP
send 11.2 and 11.5 us lower, the free on the rings 2.3 lower, the
driver's completion 1.4 higher.  READ passes 81.78 and 80.62 against
81.47 and 80.34, the drives' state deciding them; IOPS 4.66 and 4.62 M
against 4.55 and 4.63 (a 4 KiB reply is one small skb either way);
WRITE pass 78.82; fio verify clean with and without loss; no new
kernel warning.

Every other stage on nfsd's CPUs rose 8 to 12% at 256 KiB (block,
NVMe, iomap +0.93 us, sunrpc +0.68, nfsd READ +0.56, XFS +0.37), the
scheduler 22% and the workqueue 16%; round 244 measures why.

**Kept (Mike, 2 December: "ok, assuming IOPS and WRITE pass, keep it",
then "build the driver in terms of the update kmod-xsight rpm and
install it in terms of that rather than updates/"):** kernel-rpmtree
`a330cfb` ("xsight: raise xeu's TSO size to 256 KiB", Release 18 with
this round's patch as Patch16); its RPM
`kmod-16k-xsight-2.0.1_7.3.7_18.hs.558.canary-18`, built with
`build-kmod.sh` into `/var/tmp/zc-run-logs/kmod-xsight-16k-r18`, is
installed for build 558 (xeu 472A, the same srcversion as the module
tested, so loaded since the second reload at 03:06), and `updates/`
holds no xeu.  `settled.sh` holds tardis2's ports at `GSO_MAX` 262144
and xeu's `tso_max_size` at 262144.  `rpm -Uvh` also erased the
Release 17 kmods of builds 552 and 553 (one package name); they were
rebuilt from kernel-rpmtree `b4f1a54` into
`/var/tmp/zc-run-logs/kmod-xsight-r17-restore` and installed beside it
with `rpm -ivh --oldpackage` (xeu 4FE2 for each, as before).  To go
back on 558: `rpm -e` Release 18, `rpm -ivh` a Release 17 build for 558,
reload xeu, and `GSO_MAX` 65536.

**Corrected by round 244:** the 8 to 12% rise of every other stage on
nfsd's CPUs was the frequency-mode profile's, not the CPU's.  Counted
cycles (the E1 runs at a fixed 2.0 GHz) put nfsd's CPUs at about
84,000 cycles a READ at 64 KiB and 72,200 at 256 KiB, 14% (6.0 us)
less; block, NVMe, iomap, sunrpc, nfsd and XFS are flat within 2%, and
TCP/IP send 39.5% lower.  `244-colder-calls/README.md` has the
account.
